#!/usr/bin/env python3
"""GL connection fence deferral: a burst of queued fenced SUBMIT_CMD2 requests must signal EVERY sync point (the run's fences are left to its
last submit), and a lone submit must signal too (issued when the stream runs dry).

usage: vtest-fence-defer.py PHASE_HIST_GPUD_HOST        (e.g. a host build configured with -Dphase_hist=true: the deferral counters are read from its
                                                         'phase-hist fence-defer deferred=N issued=M' lines)
Phase 1 (one virgl context): fences are deferred (deferred > 0). Phase 2 (a second virgl context is live): NOTHING is deferred (deferred == 0),
because a context that may share resources with another must have its commands flushed (fence + glFlush) before the other runs; every sync
point still signals. Phase 3: a second context appears while the first has deferred fences: they are issued by its creation, all signal.
"""
import importlib.util, os, re, select, subprocess, sys, tempfile, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('vtest_import', Path(__file__).with_name('vtest-import.py'))
wire = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wire)
SUBMIT2, SYNC_CREATE, SYNC_WAIT = 24, 19, 23


def main(exe, second=False, late_second=False):
    with tempfile.TemporaryDirectory(prefix='winevenus-defer-', dir=ROOT / 'build/gpud') as scratch:
        path = Path(scratch)
        env = dict(os.environ, PS5WL_GPUD_TEST_VIRGL='1', GPUD_PHASE_HIST_INTERVAL_MS='300')
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        errlog = open(path / 'gpud.err', 'w+')
        server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render')], env=env, stderr=errlog)
        try:
            for _ in range(100):
                if (path / 'vtest').exists():
                    break
                time.sleep(0.05)
            else:
                raise RuntimeError('gpud did not listen')
            conn = wire.Conn(path / 'vtest', 'fence-defer', capset=2)
            other = wire.Conn(path / 'vtest', 'second-context', capset=2) if second else None

            def sync():
                conn.send(SYNC_CREATE, [0, 0])
                sid, = conn.recv(SYNC_CREATE, 1)
                return sid

            def submit(sid, value):
                words = [0]
                conn.send(SUBMIT2, [1, 1, 9, len(words), 9 + len(words), 1, 0, 0, 0] + words + [sid, value, 0])

            def wait(sid, value):          # as vtest-phase-hist.py: a 10 s wait, answered with an fd that becomes readable at the sync value
                conn.send(SYNC_WAIT, [0, 10000, sid, value, 0])
                conn.recv(SYNC_WAIT, 0)
                fd = conn.recv_fd()
                ready, _, _ = select.select([fd], [], [], 10)
                assert ready, 'sync point %d never signalled' % sid
                os.read(fd, 1)
                os.close(fd)

            # 1. a lone submit
            s0 = sync()
            submit(s0, 1)
            wait(s0, 1)
            print('ok   lone fenced submit signals')
            # 2. bursts: all requests are written before any is waited for, so later ones are queued behind earlier ones
            for burst in (4, 32, 200):
                syncs = [sync() for _ in range(burst)]
                for sid in syncs:
                    submit(sid, 1)
                if late_second and burst == 200:
                    other = wire.Conn(path / 'vtest', 'late-second-context', capset=2)      # appears while fences are deferred
                for sid in syncs:                      # every sync point, earliest first, must signal
                    wait(sid, 1)
                print('ok   burst of %d queued fenced submits: every sync point signals' % burst)
            # 3. a submit followed by a non-submit request (the deferred fence must be issued before the wait that depends on it)
            s1 = sync()
            submit(s1, 1)
            wait(s1, 1)
            print('ok   submit then wait')
            time.sleep(1.0)      # let a phase-hist interval report the deferral counters
            print("FENCE_DEFER PASS (all sync points signalled)")
        finally:
            server.terminate()
            server.wait(timeout=10)
            errlog.seek(0)
            err = errlog.read()
        deferred = sum(int(m) for m in re.findall(r'fence-defer deferred=(\d+)', err))
        issued = sum(int(m) for m in re.findall(r'fence-defer deferred=\d+ issued=(\d+)', err))
        print("counters: deferred=%d issued=%d" % (deferred, issued))
        if second and deferred:
            raise AssertionError('a fence was deferred while a second virgl context was live (deferred=%d)' % deferred)
        if not second and not late_second and not deferred:
            raise AssertionError('no fence was deferred with one live context (run a phase-hist build)')


if __name__ == '__main__':
    main(sys.argv[1])                       # phase 1: one context
    main(sys.argv[1], second=True)          # phase 2: a second context is live
    main(sys.argv[1], late_second=True)     # phase 3: the second context appears while fences are deferred
    print('FENCE_DEFER ALL PHASES PASS')
