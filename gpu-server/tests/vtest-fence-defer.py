#!/usr/bin/env python3
"""GL connection fence deferral: a burst of queued fenced SUBMIT_CMD2 requests must signal EVERY sync point (the run's fences are left to its
last submit), and a lone submit must signal too (issued when the stream runs dry).

usage: vtest-fence-defer.py build/gpud/host-virgl/gpud-host
"""
import importlib.util, os, select, subprocess, sys, tempfile, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('vtest_import', Path(__file__).with_name('vtest-import.py'))
wire = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wire)
SUBMIT2, SYNC_CREATE, SYNC_WAIT = 24, 19, 23


def main(exe):
    with tempfile.TemporaryDirectory(prefix='winevenus-defer-', dir=ROOT / 'build/gpud') as scratch:
        path = Path(scratch)
        env = dict(os.environ, PS5WL_GPUD_TEST_VIRGL='1')
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render')], env=env, stderr=subprocess.PIPE, text=True)
        try:
            for _ in range(100):
                if (path / 'vtest').exists():
                    break
                time.sleep(0.05)
            else:
                raise RuntimeError('gpud did not listen')
            conn = wire.Conn(path / 'vtest', 'fence-defer', capset=2)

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
                for sid in syncs:                      # every sync point, earliest first, must signal
                    wait(sid, 1)
                print('ok   burst of %d queued fenced submits: every sync point signals' % burst)
            # 3. a submit followed by a non-submit request (the deferred fence must be issued before the wait that depends on it)
            s1 = sync()
            submit(s1, 1)
            wait(s1, 1)
            print('ok   submit then wait')
            time.sleep(1.0)      # let a phase-hist interval report the deferral counters when the server runs with GPUD_PHASE_HIST_INTERVAL_MS
            print("FENCE_DEFER PASS")
        finally:
            server.terminate()
            server.wait(timeout=10)


if __name__ == '__main__':
    main(sys.argv[1])
