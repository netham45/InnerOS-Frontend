#!/usr/bin/env python3
"""Streams of different guest contexts are decoded at the same time, on resources they share, while contexts come and go (gpud: a stream whose claim covers what it can touch is decoded
without virgl_lock; vrend's context table has its own mutex).

usage: vtest-decode-outside-lock.py PATH_TO_gpud-host [--seconds 8]
(gpud-host built with -Dvirgl_gl=true and the patched virglrenderer; run it under ThreadSanitizer to look for races: build with -Db_sanitize=thread and run under `setarch x86_64 -R`;
the reports of the run are in the server log, which is written to --log when given.)

Two connections W1 and W2 share one framebuffer F (CREATE_GLOBAL by W1, ATTACH_GLOBAL by W2): W1 clears it red and W2 green, each in a loop, each waiting for the timeline point of
its own submit, so the two streams are each other's competitors for F's claim; a third thread reads F back through W2 (TRANSFER_GET in the middle of it all: the pixels are red or green, never
anything else); a fourth creates a context, a private framebuffer and a buffer, clears and reads its own framebuffer (exact pixels) and closes the context, over and over (context table
inserts and removals, EGL context creation and destruction, while the others decode).
Passes when: no thread saw an error, every private clear read back exactly, every shared read back is one of the two colours, each loop completed at least --min-loops times, and gpud is
alive at the end with no renderer error in its log."""
import argparse
import importlib.util
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import threading
import time

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('lockconc', HERE / 'vtest-virgl-lock-concurrency.py')
lc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lc)

RED, GREEN = lc.RED, lc.GREEN
ERRORS = re.compile(r'illegal|virgl_error|GL error|context lost|ctx lost|Assertion|FATAL|SIGSEGV|AddressSanitizer|runtime error', re.I)
BENIGN = re.compile(r'failed to (?:get|read|open)\b.*(?:drm|render node|dri)|Failed to open|VK_ERROR_INCOMPATIBLE_DRIVER', re.I)


def retire(sock, ident):
    """Waits for the timeline point and destroys the sync (a connection has 4096 of them)."""
    lc.wait_timeline_point(sock, ident)
    lc.send(sock, 20, [ident])


def green_clear(sock, target):
    return lc.submit_timeline_point(sock, [*lc.bind_framebuffer(target), *lc.clear_words(0, 0x3f800000)])


def receive_any(sock):
    """The 1024 bytes that follow lc.request_red_frame (lc.receive_frame, without its colour check)."""
    with sock.makefile('rb', buffering=0) as stream:
        data = bytearray()
        while len(data) < 1024:
            pixels = stream.read(1024 - len(data))
            if not pixels:
                raise RuntimeError('frame readback stopped before 1024 bytes')
            data.extend(pixels)
    return bytes(data)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('gpud')
    ap.add_argument('--seconds', type=float, default=8)
    ap.add_argument('--min-loops', type=int, default=20)
    ap.add_argument('--log')
    ap.add_argument('--max-pool-contexts', type=int, default=12, help='the host-test hook of vrend 0184 counts the contexts the surfaceless pool made: a thread that kept its own host context would make one per connection')
    a = ap.parse_args()
    root = HERE.parents[1]
    errors, counts = [], {'W1': 0, 'W2': 0, 'reader': 0, 'churn': 0}
    with tempfile.TemporaryDirectory(prefix='decode-outside-lock-', dir=root / 'build') as scratch:
        work = Path(scratch)
        log = work / 'gpud.log'
        env = dict(os.environ, PS5WL_GPUD_TEST_VIRGL='1', GALLIUM_DRIVER='zink', LIBGL_ALWAYS_SOFTWARE='true', mesa_glthread='false', EGL_PLATFORM='surfaceless',
                   VK_ICD_FILENAMES=os.environ.get('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json'), VIRGL_LOG_LEVEL='warning',
                   PS5WL_TEST_POOL_LOG=str(work / 'pool'), TSAN_OPTIONS=os.environ.get('TSAN_OPTIONS', 'halt_on_error=0 history_size=4'))
        with log.open('w') as output:
            server = subprocess.Popen([a.gpud, str(work / 'vtest'), str(work / 'render')], env=env, stdout=output, stderr=output)
            try:
                for _ in range(1200):
                    if (work / 'vtest').exists():
                        break
                    if server.poll() is not None:
                        sys.exit('gpud exited during startup')
                    time.sleep(.05)
                else:
                    sys.exit('vtest did not start')
                path = work / 'vtest'
                target = 9100
                stop = time.monotonic() + a.seconds
                with lc.context(path, 'shared-writer-1') as w1, lc.context(path, 'shared-writer-2') as w2, lc.context(path, 'shared-reader') as rd:
                    lc.allocate_framebuffer(w1, target)
                    for s in (w2, rd):
                        lc.send(s, lc.ATTACH_GLOBAL, [target])
                        if lc.receive(s, lc.ATTACH_GLOBAL, 1) != (0,):
                            sys.exit('could not share the framebuffer')

                    def loop(name, fn):
                        try:
                            while time.monotonic() < stop and not errors:
                                fn()
                                counts[name] += 1
                        except BaseException as e:      # noqa: BLE001 - the test reports whatever a thread hit
                            errors.append(f'{name}: {e!r}')

                    def w1_step():
                        retire(w1, lc.submit_red_clear(w1, target))

                    def w2_step():
                        retire(w2, green_clear(w2, target))

                    def reader_step():
                        lc.request_red_frame(rd, target)
                        got = receive_any(rd)
                        if got not in (RED * 256, GREEN * 256):
                            raise RuntimeError(f'shared read-back saw {got!r}, neither the red nor the green clear')

                    def churn_step():
                        with lc.context(path, 'churn') as c:
                            ident = 9200 + counts['churn'] % 50
                            lc.allocate_framebuffer(c, ident)
                            retire(c, lc.submit_red_clear(c, ident))
                            lc.request_red_frame(c, ident)
                            got = receive_any(c)
                            if got != RED * 256:
                                raise RuntimeError(f'private framebuffer read back {got!r}, not the red it was cleared to')
                            lc.send(c, lc.CREATE_GLOBAL, [9300 + counts['churn'] % 50, 0, 64, 1 << 17, 16, 1, 1, 1, 0, 0, 0])
                            lc.receive(c, lc.CREATE_GLOBAL, 1)

                    threads = [threading.Thread(target=loop, args=(n, f)) for n, f in (('W1', w1_step), ('W2', w2_step), ('reader', reader_step), ('churn', churn_step))]
                    for t in threads:
                        t.start()
                    for t in threads:
                        t.join(timeout=a.seconds + 60)
                    hung = [t for t in threads if t.is_alive()]
                if hung:
                    errors.append('a thread did not finish: a hang')
                alive = server.poll() is None
            finally:
                if server.poll() is None:
                    server.terminate()
                    try:
                        server.wait(timeout=30)
                    except subprocess.TimeoutExpired:
                        server.kill()
        text = log.read_text(errors='replace')
        pool = (work / 'pool').read_text().count('x') if (work / 'pool').exists() else 0
        if a.log:
            Path(a.log).write_text(text)
    bad = [l for l in text.splitlines() if ERRORS.search(l) and not BENIGN.search(l)]
    print('loops:', counts, 'pool contexts made:', pool)
    ok = not errors and alive and not bad and all(counts[n] >= a.min_loops for n in counts) and pool <= a.max_pool_contexts
    for e in errors:
        print('FAIL:', e)
    if not alive:
        print('FAIL: gpud died')
    for l in bad[:10]:
        print('FAIL: server:', l[:200])
    for n in counts:
        if counts[n] < a.min_loops:
            print(f'FAIL: {n} made only {counts[n]} loops')
    if pool > a.max_pool_contexts:
        print(f'FAIL: the pool made {pool} contexts (more than {a.max_pool_contexts}): host contexts are not given back')
    print('VTEST_DECODE_OUTSIDE_LOCK_RESULT', 'PASS' if ok else 'FAIL')
    sys.exit(0 if ok else 1)


main()
