#!/usr/bin/env python3
"""Default-off gpud phase histograms on the real gpud code and vrend.

usage: vtest-phase-hist.py build/gpud/host-virgl-hist/gpud-host
(a gpud built with -Dphase_hist=true). Submits real virgl command streams with
fence sync points, waits for each fence through SYNC_WAIT (a blocking fd, no
polling) and checks the drained interval lines name: the command class with its
count and stages, the vrend fence submit-to-retire latency with a count equal to
the number of fenced submits, and what woke the fence poll. Also checks that
the ordinary build (no -Dphase_hist) prints no phase-hist line.
Host software GL is only the native fixture renderer, never guest acceptance.
"""
import importlib.util
import os
from pathlib import Path
import re
import select
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('vtest_import', Path(__file__).with_name('vtest-import.py'))
wire = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wire)
SYNC_CREATE, SYNC_WAIT, SUBMIT2 = 19, 23, 24
FENCED = 40


def collect(exe, hist, interval_ms='300'):
    lines = []
    with tempfile.TemporaryDirectory(prefix='winevenus-phase-hist-', dir=ROOT / 'build/gpud') as scratch:
        path = Path(scratch)
        env = dict(os.environ)
        env['PS5WL_GPUD_TEST_VIRGL'] = '1'
        env['GPUD_PHASE_HIST_INTERVAL_MS'] = interval_ms
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        log = open(path / 'gpud.log', 'w+')
        server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render')], env=env, stderr=log)
        conn = None
        try:
            for _ in range(200):
                if (path / 'vtest').exists():
                    break
                if server.poll() is not None:
                    raise RuntimeError('gpud exited before listening')
                time.sleep(0.05)
            else:
                raise RuntimeError('gpud did not listen')
            conn = wire.Conn(path / 'vtest', 'phase-hist', capset=2)
            conn.send(SYNC_CREATE, [0, 0])
            sync, = conn.recv(SYNC_CREATE, 1)
            nop = [0]  # VIRGL_CCMD_NOP: a real stream the renderer decodes
            for i in range(1, FENCED + 1):
                conn.send(SUBMIT2, [1, 1, 9, len(nop), 9 + len(nop), 1, 0, 0, 0] + nop + [sync, i, 0])
                conn.send(SYNC_WAIT, [0, 10000, sync, i, 0])
                conn.recv(SYNC_WAIT, 0)
                fd = conn.recv_fd()
                ready, _, _ = select.select([fd], [], [], 10)
                assert ready, 'fence %d never retired' % i
                os.read(fd, 1)
                os.close(fd)
            # let at least one report interval elapse after the last request
            time.sleep(0.8)
        finally:
            if conn:
                conn.s.close()
            server.terminate()
            try:
                server.wait(10)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
            log.seek(0)
            lines = log.read().splitlines()
    return lines


def run(hist_exe, plain_exe):
    failures = []

    def check(name, ok):
        print(('ok   ' if ok else 'FAIL ') + name, flush=True)
        if not ok:
            failures.append(name)

    lines = collect(hist_exe, True)
    ph = [l for l in lines if 'gpud phase-hist' in l]
    sub = [l for l in ph if 'cmd=SUBMIT_CMD2' in l]
    fence = [l for l in ph if ' fence n=' in l]
    check('submit lines appear', bool(sub))
    n = sum(int(re.search(r' n=(\d+) ', l).group(1)) for l in sub)
    check('SUBMIT_CMD2 count == fenced submits (%d)' % n, n == FENCED)
    check('SUBMIT_CMD2 lines carry wall p50/p95/p99/max and the stages that ran',
          all(re.search(r'wall_us p50=\d+ p95=\d+ p99=\d+ max=\d+ avg=\d+', l) and 'vrend=' in l and 'submit=' in l
              and 'fence=' in l for l in sub))
    check('SYNC_WAIT class counted too',
          sum(int(re.search(r' n=(\d+) ', l).group(1)) for l in ph if 'cmd=SYNC_WAIT' in l) == FENCED)
    fn = sum(int(re.search(r' fence n=(\d+)', l).group(1)) for l in fence)
    check('every fence submit-to-retire latency recorded (n=%d)' % fn, fn == FENCED)
    check('fence line carries p50/p95/p99/max, retire callbacks and the poll wake split',
          all(re.search(r'submit_to_retire_us p50=\d+ p95=\d+ p99=\d+ max=\d+ \| retire_callbacks=\d+ retired=\d+ \| '
                        r'accept-poll wake pipe=\d+ timeout_pending=\d+ timeout_idle=\d+ socket=\d+ pending_now=\d+', l)
              for l in fence))
    retired = sum(int(re.search(r' retired=(\d+)', l).group(1)) for l in fence)
    check('retired fences == fenced submits', retired == FENCED)
    wakes = sum(int(re.search(r'pipe=(\d+)', l).group(1)) + int(re.search(r'timeout_pending=(\d+)', l).group(1))
                for l in fence)
    check('fence retirement was woken by the vrend pipe or the pending-fence fallback (%d wakes)' % wakes, wakes >= 1)
    # Deltas: the second interval after the burst must not repeat the counts.
    check('intervals are drained deltas (no line repeats the totals)', all(
        int(re.search(r' n=(\d+) ', l).group(1)) <= FENCED for l in sub))

    plain = collect(plain_exe, False)
    check('default build prints no phase-hist line', not any('gpud phase-hist' in l for l in plain))
    print('VTEST_PHASE_HIST_RESULT %s (%d failed)' % ('FAIL' if failures else 'PASS', len(failures)))
    if failures:
        print('\n'.join(ph[:20]), file=sys.stderr)
    return 1 if failures else 0


if __name__ == '__main__':
    if len(sys.argv) != 3:
        raise SystemExit(__doc__ + '\nsecond argument: the ordinary gpud-host (no phase_hist)')
    raise SystemExit(run(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()))
