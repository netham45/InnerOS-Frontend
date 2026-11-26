#!/usr/bin/env python3
"""Many concurrent small in-place resources (capacity test for the RAMMAP slot problem).

usage: vtest-attach-scale.py gpud-host-inplace [N=12000]
g44 (Superposition) ran out of RAMMAP call slots at ~4000 live resources of ~77 KB
(309 MB). This attaches N small scattered resources (1-5 groups of 16 KiB each,
unique guest groups), moves data through random samples, churns (free half,
attach as many new ones, three waves), checks every attach succeeds, the attach
rate stays flat (no per-attach cost growing with the number of live
resources), and that releasing everything leaves no window. Needs a RAMMAP
library/fake core without the 4000-call cap (see the build notes in DESIGN.md).
"""
import importlib.util
import os
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('attach_runs', Path(__file__).with_name('vtest-attach-runs.py'))
ar = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ar)
wire = ar.wire
RAM = 1536 << 20
GROUP = 0x4000


def run(exe, n):
    failures = []

    def check(name, ok):
        print(('ok   ' if ok else 'FAIL ') + name, flush=True)
        if not ok:
            failures.append(name)

    rnd = random.Random(7)
    groups = list(range(RAM // GROUP))
    rnd.shuffle(groups)
    with tempfile.TemporaryDirectory(prefix='winevenus-attach-scale-', dir=ROOT / 'build/gpud') as scratch:
        path = Path(scratch)
        guest = path / 'guest-ram'
        with open(guest, 'wb') as f:
            f.truncate(RAM)
        gfd = os.open(guest, os.O_RDWR)
        env = dict(os.environ)
        env['PS5WL_GPUD_TEST_VIRGL'] = '1'
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        log = open(path / 'gpud.log', 'w+')
        server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render'), str(guest)], env=env, stderr=log)
        conns = []
        try:
            for _ in range(200):
                log.seek(0)
                if 'gpud inplace ready' in log.read():
                    break
                if server.poll() is not None:
                    raise RuntimeError('gpud exited before ready')
                time.sleep(0.05)
            else:
                raise RuntimeError('gpud did not arm within 10 seconds')
            a = wire.Conn(path / 'vtest', 'scale', capset=2)
            conns.append(a)
            maps = lambda: sum(1 for l in Path('/proc/%d/maps' % server.pid).read_text().splitlines() if 'guest-ram' in l)

            live = {}                                   # rid -> list of (group index)
            free_groups = groups[:]
            next_rid = [10000]

            def attach_one():
                k = rnd.choice((1, 1, 1, 2, 3, 5))
                if len(free_groups) < k:
                    return None
                gs = [free_groups.pop() for _ in range(k)]
                rid = next_rid[0]; next_rid[0] += 1
                if ar.status(a, ar.CREATE, [rid, 0, 64, 16, 4096, 1, 1, 1, 0, 0, 0]):
                    free_groups.extend(gs)
                    return 'create'
                runs = [(g * GROUP + (0x1000 if i == 0 else 0), 0x1000 if i == 0 else GROUP) for i, g in enumerate(gs)]
                rc = ar.status(a, ar.ATTACH_RUNS, [rid, len(runs), 0, len(runs)] + ar.run_words(runs))
                if rc:
                    free_groups.extend(gs)
                    a.send(ar.UNREF_GLOBAL, [rid])
                    return rc
                live[rid] = (gs, runs[0][0])
                return 0

            def attach_many(count):
                t0 = time.monotonic()
                bad = []
                for _ in range(count):
                    r = attach_one()
                    if r:
                        bad.append(r)
                return time.monotonic() - t0, bad

            def xfer(rid, direction):
                words = [ar.cmd0(ar.CCMD_TRANSFER3D, 13)] + [rid, 0, 0, 0, 0, 0, 0, 0, 4096, 1, 1, 0] + [direction]
                a.send(24, [1, 1, 9, len(words), 9 + len(words), 0, 0, 0, 0] + words)
                a.send(ar.GET_STATUS)
                return a.recv(ar.GET_STATUS, 1)[0]

            def sample(k):
                ok = True
                for rid in rnd.sample(sorted(live), min(k, len(live))):
                    off = live[rid][1]
                    data = ar.pattern(rid & 0xff, 4096)
                    os.pwrite(gfd, data, off)
                    ok &= xfer(rid, ar.TO_HOST) == 0
                    os.pwrite(gfd, b'\0' * 4096, off)
                    ok &= xfer(rid, ar.FROM_HOST) == 0 and os.pread(gfd, 4096, off) == data
                return ok

            # 1. fill: the rate of the first and the last quarter must be comparable
            quarters = []
            for q in range(4):
                dt, bad = attach_many(n // 4)
                quarters.append(dt)
                if bad:
                    break
            print('attach seconds per quarter of %d resources: %s' % (n, ' '.join('%.2f' % x for x in quarters)), flush=True)
            check('%d concurrent small resources attached in place (live %d)' % (n, len(live)), len(live) >= n)
            check('no refusal while filling (first: %s)' % (bad[:1],), not bad)
            check('attach cost does not grow with the live count (last quarter %.2fs vs first %.2fs)' % (quarters[-1], quarters[0]),
                  quarters[-1] < quarters[0] * 3 + 1.0)
            check('random resources move data through their windows', sample(40))
            check('connection alive', a.alive())
            # 2. churn waves
            for wave in range(3):
                victims = rnd.sample(sorted(live), len(live) // 2)
                for rid in victims:
                    gs, _ = live.pop(rid)
                    free_groups.extend(gs)
                    a.send(ar.UNREF_GLOBAL, [rid])
                check('wave %d: released %d, still alive' % (wave, len(victims)), a.alive())
                dt, bad = attach_many(len(victims))
                check('wave %d: re-attached %d resources in %.2fs with no refusal (live %d)' % (wave, len(victims), dt, len(live)), not bad)
                check('wave %d: data still moves' % wave, sample(20))
            # 3. everything released
            for rid in list(live):
                a.send(ar.UNREF_GLOBAL, [rid])
            live.clear()
            check('all released, connection alive', a.alive())
            for _ in range(200):
                if not maps():
                    break
                time.sleep(0.05)
            check('no window left mapped', maps() == 0)
        finally:
            for conn in conns:
                try:
                    conn.s.close()
                except Exception:
                    pass
            server.terminate()
            try:
                server.wait(20)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
            if failures or sys.exc_info()[0] or server.returncode not in (0, -15):
                log.seek(0)
                print('gpud-host-inplace log:\n' + log.read()[-3000:], file=sys.stderr)
            os.close(gfd)
    print('VTEST_ATTACH_SCALE_RESULT %s (%d failed)' % ('FAIL' if failures else 'PASS', len(failures)))
    return 1 if failures else 0


if __name__ == '__main__':
    if len(sys.argv) not in (2, 3):
        raise SystemExit(__doc__)
    raise SystemExit(run(Path(sys.argv[1]).resolve(), int(sys.argv[2]) if len(sys.argv) == 3 else 12000))
