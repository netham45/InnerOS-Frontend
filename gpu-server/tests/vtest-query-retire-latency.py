#!/usr/bin/env python3
"""A fence whose stream held a GL query retires within a few milliseconds of the query's result appearing, not on a 20 ms timer.

Build gpud-host with -Dvirgl_gl=true, patched virglrenderer (core/patches, 0084 has the query gate) and run:
python3 gpu-server/tests/vtest-query-retire-latency.py build/gpud/host/gpud-host [--expect pass|fail]

KWin's composite carries a render-time query, a game's frame carries occlusion queries; their fences retire only on the context owner's
thread, which polls when the vrend sync thread wakes it and, when that poll retires nothing (the renderer lock was taken by another
connection's submit, or a query has no result yet), again after a wait.  That wait was a fixed 20 ms (vtest.c): KWin's composite fence,
ready on the GPU after about a millisecond, retired 20 ms later and a 60 Hz desktop beside a game ran at 30-40 frames per second.

The test submits a stream with a query on a context vrend gates (the "query-prefix-blocked" name: the query reads as unavailable while the
gate pipe is empty), lets the owner poll for a random 0-12 ms, opens the gate and times the fence's retirement; sixty rounds.  Whenever
the owner's poll retired nothing (the renderer lock was not free to it) the old rule came back 20 ms later: about two rounds in five took
8-20 ms (p90 17-18 ms, max 19-20 ms over three runs of the old binary).  The new rule (1 ms for a busy lock, 1, 1, 2, 2, 4, 4 ... ms for
a query without a result) finished the gate's fence in 0.1 ms at the median, p90 0.7 ms, max 6.2 ms over 300 rounds (one round of 120
took 12.8 ms on a loaded host).  Passes with p90 under 8 ms and no round over 15 ms; --expect fail is the mutant check (the same numbers
against the old binary must not pass).

--contenders N adds N connections submitting empty fenced streams back to back, so the renderer lock is seldom free and somebody is queued behind its
holder (a game beside a compositor).  The owner's poll queues for the lock for up to 2 ms (gpud_fair_timedlock) instead of try-locking it, and
--max-lock-busy K (a -Dphase_hist build) fails when more than K polls still gave up on the lock: with three contenders the try-lock rule found it
taken 2-21 times in a run, the queued rule 0 times (nine runs); the retire latency itself stays inside the host's noise."""
import argparse
import importlib.util
import os
from pathlib import Path
import random
import re
import select
import statistics
import subprocess
import sys
import tempfile
import threading
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
spec = importlib.util.spec_from_file_location('lockconc', HERE / 'vtest-virgl-lock-concurrency.py')
lc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lc)

ROUNDS = 60
MAX_FIRST_POLL_FAIL_MS = 12
P90_LIMIT_MS = 8.0
MAX_LIMIT_MS = 15.0


def query_words(handle, resource):
    # CREATE_OBJECT(query, occlusion, result in `resource`), BEGIN_QUERY, END_QUERY, GET_QUERY_RESULT (wait): the stream's fence is then
    # covered by this query, as a composite's fence is by its render-time query.
    return [1 | (9 << 8) | (4 << 16), handle, 0, 0, resource,
            19 | (1 << 16), handle, 20 | (1 << 16), handle, 21 | (2 << 16), handle, 1]


def contend(path, count, stop, report):
    # `count` more connections submit empty fenced streams back to back: each submit takes the renderer lock for a moment, so the lock is seldom free and somebody is
    # nearly always queued behind its holder (what a game and a compositor do to each other's connection).
    def loop(index):
        submits = 0
        try:
            with lc.context(path, f'contender-{index}') as sock:
                while not stop.is_set():
                    ident = lc.submit_timeline_point(sock, (0,))
                    lc.send(sock, 20, [ident])        # SYNC_UNREF: the table of sync objects holds 4095
                    submits += 1
        except (RuntimeError, OSError) as error:
            report[index] = (submits, f'{type(error).__name__}: {error}')
        else:
            report[index] = (submits, None)
    threads = [threading.Thread(target=loop, args=(i,), daemon=True) for i in range(count)]
    for t in threads:
        t.start()
    return threads


def run_rounds(path, gate_write, gate_read, rounds, contenders=0):
    stop = threading.Event()
    report = {}
    threads = contend(path, contenders, stop, report)
    try:
        return run_gated_rounds(path, gate_write, gate_read, rounds)
    finally:
        stop.set()
        for t in threads:
            t.join(10)
        for index, (submits, error) in sorted(report.items()):
            print(f'contender {index}: {submits} submits' + (f', ended early: {error}' if error else ''))


def run_gated_rounds(path, gate_write, gate_read, rounds):
    lags = []
    with lc.context(path, 'query-prefix-blocked') as writer:
        resource = 9040
        lc.send(writer, lc.CREATE_GLOBAL, [resource, 0, 64, 1 << 17, 16, 1, 1, 1, 0, 0, 0])
        if lc.receive(writer, lc.CREATE_GLOBAL, 1) != (0,):
            raise RuntimeError('could not create the query result backing')
        for i in range(rounds):
            ident = lc.submit_timeline_point(writer, query_words(9100 + i, resource))
            with os.fdopen(lc.timeline_wait_fd(writer, ident), 'rb', buffering=0) as ready:
                delay = random.uniform(0, MAX_FIRST_POLL_FAIL_MS)
                time.sleep(delay / 1000)
                if select.select([ready], [], [], 0)[0]:
                    raise RuntimeError('the query-gated fence retired while the gate was closed')
                start = time.monotonic()
                gate_write.write(b'\x01')
                if not select.select([ready], [], [], 5)[0] or ready.read(1) != b'\x01':
                    raise RuntimeError('the query-gated fence did not retire after the gate opened')
                lags.append((time.monotonic() - start) * 1000)
                if os.environ.get('QUERY_RETIRE_VERBOSE'):
                    print(f'round {i}: gate opened after {delay:.1f} ms, fence retired {lags[-1]:.2f} ms later')
            os.read(gate_read.fileno(), 1)   # close the gate again for the next round
    return lags


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('gpud')
    ap.add_argument('--expect', choices=['pass', 'fail'], default='pass')
    ap.add_argument('--rounds', type=int, default=ROUNDS)
    ap.add_argument('--contenders', type=int, default=0, help='connections submitting empty fenced streams back to back during the rounds (the renderer lock is then seldom free)')
    ap.add_argument('--max-lock-busy', type=int, help="fail when the owner's polls found the renderer lock taken (and gave up after queueing for it) more often than this; needs a -Dphase_hist build")
    ap.add_argument('--show-log', metavar='TEXT', help="print gpud's log lines containing TEXT (a -Dphase_hist build: 'query-poll')")
    args = ap.parse_args()
    with tempfile.TemporaryDirectory(prefix='query-retire-latency-', dir=ROOT / 'build') as scratch:
        work = Path(scratch)
        log = work / 'gpud.log'
        env = dict(os.environ)
        env['PS5WL_GPUD_TEST_VIRGL'] = '1'
        env['GALLIUM_DRIVER'] = 'zink'
        env['VIRGL_LOG_LEVEL'] = 'warning'
        env['LIBGL_ALWAYS_SOFTWARE'] = 'true'
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        gate_r, gate_w = os.pipe()
        with log.open('w') as output, os.fdopen(gate_r, 'rb', buffering=0) as gate_read, \
             os.fdopen(gate_w, 'wb', buffering=0) as gate_write:
            env['GPUD_HOST_TEST_VIRGL_QUERY_GATE'] = str(gate_read.fileno())
            server = subprocess.Popen([args.gpud, str(work / 'vtest'), str(work / 'render')],
                                      env=env, stdout=output, stderr=output, pass_fds=(gate_read.fileno(),))
            try:
                for _ in range(200):
                    if (work / 'vtest').exists():
                        break
                    if server.poll() is not None:
                        raise RuntimeError('gpud exited during startup')
                    time.sleep(.05)
                else:
                    raise RuntimeError('vtest did not start')
                lags = run_rounds(work / 'vtest', gate_write, gate_read, args.rounds, args.contenders)
            except BaseException:
                print(log.read_text(errors='replace')[-6000:], file=sys.stderr)
                raise
            finally:
                server.terminate()
                try:
                    server.wait(10)
                except subprocess.TimeoutExpired:
                    server.kill()
                    server.wait()
            lines = log.read_text(errors='replace').splitlines()
            shown = [line for line in lines if args.show_log and args.show_log in line]
            busy_counts = [int(m.group(1)) for line in lines for m in [re.search(r'query-poll .*?lock_busy=(\d+)', line)] if m]
    for line in shown:
        print(line)
    lags.sort()
    median, p90, worst = statistics.median(lags), lags[int(len(lags) * .9)], lags[-1]
    print(f'query-gated fence retired after the gate opened: median {median:.2f} ms, p90 {p90:.2f} ms, max {worst:.2f} ms over {len(lags)} rounds')
    ok = p90 < P90_LIMIT_MS and worst < MAX_LIMIT_MS
    if args.max_lock_busy is not None:
        if not busy_counts:
            raise RuntimeError("no 'query-poll' phase-hist line in gpud's log: build with -Dphase_hist=true")
        print(f'owner polls that found the renderer lock taken after queueing for it: {sum(busy_counts)} (limit {args.max_lock_busy})')
        ok = ok and sum(busy_counts) <= args.max_lock_busy
    print('RESULT', 'PASS' if ok else 'FAIL')
    return 0 if ok == (args.expect == 'pass') else 1


if __name__ == '__main__':
    sys.exit(main())
