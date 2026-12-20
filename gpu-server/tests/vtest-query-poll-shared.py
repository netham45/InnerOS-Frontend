#!/usr/bin/env python3
"""The owner's poll of a query-gated fence reserves the result buffers of its pending queries, not every resource its connection shares.

Build gpud-host with -Dvirgl_gl=true, the patched virglrenderer (core/patches, 0181 names the result buffers; 0084 has the query gate; the clear delay
is -DPS5WL_GPUD_TEST_SLOW_GL_FENCE=1) and run:
python3 gpu-server/tests/vtest-query-poll-shared.py build/gpud/host/gpud-host [--expect pass|fail]

KWin imports the frame buffers of the games it composites, so a frame buffer sits in the shared set of KWin's connection; a game that draws into it holds it
reserved for the whole of its submit.  The composite's fence is gated on a render-time query, retires on the owner's poll, and that poll reserved every shared
buffer of the connection before it ran: it waited for the game's submit (and the game's next submit for it).  The result buffer of the query is the only
resource the poll uses.

Connection W ("slow-native-framebuffer-clear": its clear sleeps 2 s in a native span with the framebuffer reserved) and connection Q ("query-prefix-blocked": its
query reads as unavailable until the gate pipe has a byte) share the framebuffer F.
  1. Q's result buffer is private to Q.  W is inside its clear on F.  Q submits a stream with a query and its fence, the gate opens: the fence must retire in
     well under a second, long before W's clear ends.  (Old poll: it waited for the clear, ~2 s.)
  2. The result buffer is shared with W too, so W's clear has it reserved.  The same fence must NOT retire while W is inside the clear (the poll writes the result
     into a buffer W's span owns) and must retire once the clear ends.
RESULT PASS when both hold; --expect fail is the mutant check against the old binary (check 1 fails)."""
import argparse
import importlib.util
import os
from pathlib import Path
import select
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
spec = importlib.util.spec_from_file_location('lockconc', HERE / 'vtest-virgl-lock-concurrency.py')
lc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lc)
spec = importlib.util.spec_from_file_location('retire', HERE / 'vtest-query-retire-latency.py')
retire = importlib.util.module_from_spec(spec)
spec.loader.exec_module(retire)

# The gate hook makes the owner's poll wait natively (up to 500 ms a poll, its reservations held) until the gate opens, so the clearing connection's span
# starts within ~0.6 s of its submit and then lasts 2 s: the gate opens 1.2 s after the submit, inside the span, and the fence is read 0.5 s later.
GATE_OPEN_S = 1.2
QUICK_S = 0.5
CLEAR_LEFT_S = 0.6   # at least this much of the span is left when the gate opens


def make_result_buffer(sock, ident):
    lc.send(sock, lc.CREATE_GLOBAL, [ident, 0, 64, 1 << 17, 16, 1, 1, 1, 0, 0, 0])
    if lc.receive(sock, lc.CREATE_GLOBAL, 1) != (0,):
        raise RuntimeError('could not create the query result backing')


def share(sock, ident):
    lc.send(sock, lc.ATTACH_GLOBAL, [ident])
    if lc.receive(sock, lc.ATTACH_GLOBAL, 1) != (0,):
        raise RuntimeError(f'could not share resource {ident}')


def round_trip(path, log, server, gate_write, gate_read, frame, result, handle, share_result):
    """One clear on `frame` by W while Q's fence (gated on a query into `result`) waits.  Returns (seconds the fence took after the gate opened, the clear still running then)."""
    with lc.context(path, 'slow-native-framebuffer-clear') as writer, lc.context(path, 'query-prefix-blocked') as poller, \
         ThreadPoolExecutor(max_workers=1) as pool:
        lc.allocate_framebuffer(writer, frame)
        share(poller, frame)
        make_result_buffer(poller, result)
        if share_result:
            share(writer, result)
        # Q's stream goes in first (a submit of Q's would itself wait for W's span on the shared framebuffer); its fence waits for the gate.
        ident = lc.submit_timeline_point(poller, retire.query_words(handle, result))
        with os.fdopen(lc.timeline_wait_fd(poller, ident), 'rb', buffering=0) as ready:
            clear = pool.submit(lc.submit_red_clear, writer, frame)
            time.sleep(GATE_OPEN_S)
            if clear.done():
                raise RuntimeError('the clear did not sleep in its native span (build with -DPS5WL_GPUD_TEST_SLOW_GL_FENCE=1)')
            opened = time.monotonic()
            gate_write.write(b'\x01')
            got = bool(select.select([ready], [], [], QUICK_S)[0])
            took = time.monotonic() - opened
            still_clearing = not clear.done()
            if not got:
                if not select.select([ready], [], [], 6)[0] or ready.read(1) != b'\x01':
                    raise RuntimeError('the query-gated fence never retired after the clear ended')
                took = time.monotonic() - opened
            else:
                ready.read(1)
        lc.wait_timeline_point(writer, clear.result(timeout=8))
    os.read(gate_read.fileno(), 1)   # close the gate again
    return took, got, still_clearing


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('gpud')
    ap.add_argument('--expect', choices=['pass', 'fail'], default='pass')
    args = ap.parse_args()
    with tempfile.TemporaryDirectory(prefix='query-poll-shared-', dir=ROOT / 'build') as scratch:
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
                path = work / 'vtest'
                private, private_quick, private_clearing = round_trip(path, log, server, gate_write, gate_read, 9050, 9051, 9200, False)
                shared, shared_quick, shared_clearing = round_trip(path, log, server, gate_write, gate_read, 9052, 9053, 9201, True)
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
    ok1 = private_quick and private_clearing
    ok2 = not shared_quick and shared >= CLEAR_LEFT_S
    print(f'private result buffer: fence retired {private * 1000:.0f} ms after the gate opened (within {QUICK_S} s: {private_quick}), the clear still running: {private_clearing} -> {"ok" if ok1 else "FAIL"}')
    print(f'result buffer shared with the clearing connection: fence retired {shared * 1000:.0f} ms after the gate opened (within {QUICK_S} s: {shared_quick}) -> {"ok" if ok2 else "FAIL"}')
    ok = ok1 and ok2
    print('RESULT', 'PASS' if ok else 'FAIL')
    return 0 if ok == (args.expect == 'pass') else 1


if __name__ == '__main__':
    sys.exit(main())
