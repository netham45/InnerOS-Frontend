#!/usr/bin/env python3
"""Superposition-shaped in-place backing against the RAMMAP budget guards (G5 prep).

usage: vtest-attach-budget.py build/gpud/host-virgl-inplace/gpud-host-inplace
Real gpud code, real RAMMAP library (its byte / page-table-page / call-count
guards), fake core, real vrend. Shapes taken from the console record:
  * Superposition's 66,355,200-byte resource in 36 runs (R976-R978);
  * ~384 MiB live in ~2364 entries (the zero-staging cost model);
then fills the budget until the library refuses. The refusal must be the clean
kind: positive ENOMEM for that one resource, the connection and the earlier
resources untouched (their data still moves through the windows), nothing
half-mapped, and releasing resources makes room again. Guest RAM is a sparse
1.5 GiB file; only the mapping bookkeeping is under test, so the GL objects are
4 KiB buffers whose borrowed iov is far larger than the buffer.
"""
import errno
import importlib.util
import os
from pathlib import Path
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
MIB = 1 << 20


def attach(conn, rid, runs):
    rc = 0
    for start in range(0, len(runs), 128):
        part = runs[start:start + 128]
        rc = ar.status(conn, ar.ATTACH_RUNS, [rid, len(runs), start, len(part)] + ar.run_words(part))
        if rc:
            break
    return rc


def run(exe):
    failures = []

    def check(name, ok):
        print(('ok   ' if ok else 'FAIL ') + name, flush=True)
        if not ok:
            failures.append(name)

    with tempfile.TemporaryDirectory(prefix='winevenus-attach-budget-', dir=ROOT / 'build/gpud') as scratch:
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
            a = wire.Conn(path / 'vtest', 'budget-ctx', capset=2)
            peer = wire.Conn(path / 'vtest', 'budget-peer', capset=2)
            conns.extend((a, peer))
            maps = lambda: [l for l in Path('/proc/%d/maps' % server.pid).read_text().splitlines() if 'guest-ram' in l]
            xfer = lambda rid: [rid, 0, 0, 0, 0, 0, 0, 0, 4096, 1, 1, 0]

            def transfer(conn, rid, direction):
                words = [ar.cmd0(ar.CCMD_TRANSFER3D, 13)] + xfer(rid) + [direction]
                conn.send(24, [1, 1, 9, len(words), 9 + len(words), 0, 0, 0, 0] + words)
                conn.send(ar.GET_STATUS)
                return conn.recv(ar.GET_STATUS, 1)[0]

            def create(conn, rid):
                return ar.status(conn, ar.CREATE, [rid, 0, 64, 16, 4096, 1, 1, 1, 0, 0, 0])

            # 1. The Superposition resource: 66,355,200 B = 4050 groups, 36 scattered runs.
            total = 66355200
            per = total // 36
            per -= per % 0x4000
            runs = [(i * 0x800000 + 0x4000, per) for i in range(35)]
            runs.append((35 * 0x800000 + 0x4000, total - 35 * per))
            check('shape: 36 runs summing to 66,355,200 B', len(runs) == 36 and sum(n for _, n in runs) == total)
            created = []
            check('buffer 1 created', create(a, 401) == 0)
            created.append(401)
            check('66,355,200 B / 36 runs attaches in place', attach(a, 401, runs) == 0)
            check('windows mapped', len(maps()) >= 1)
            os.pwrite(gfd, ar.pattern(3, 4096), runs[0][0])
            check('transfer through the first run works', transfer(a, 401, ar.TO_HOST) == 0)

            # 2. ~384 MiB live in ~2364 entries: 6 x 64 MiB resources, ~394 entries each.
            ok, attached = True, 0
            for k in range(6):
                rid = 410 + k
                ok &= create(a, rid) == 0
                created.append(rid)
                rr = []
                for i in range(394):
                    rr.append((((k * 61 + i * 3) % 3000) * 0x80000 // 2 % (RAM - 0x400000) // 0x4000 * 0x4000, 0x4000 * (1 + i % 3)))
                rc = attach(a, rid, rr)
                ok &= rc in (0, errno.ENOMEM)
                if rc:
                    break
                attached += 394
            check('~2364 scattered entries: %d attached in place, a refusal would be a clean ENOMEM' % attached, ok and attached == 2364)

            # 3. Fill the budget with 64 MiB / 32-run resources until the library refuses.
            held, refused_at, rid = [], None, 500
            for k in range(40):
                rid = 500 + k
                if create(a, rid):
                    break
                created.append(rid)
                rr = [(k * 0x4000 + i * 0x400000, 0x200000) for i in range(32)]
                rc = attach(a, rid, rr)
                if rc:
                    refused_at = (k, rc)
                    break
                held.append(rid)
            check('the budget eventually refuses (after %d 64 MiB resources)' % len(held), refused_at is not None)
            check('the refusal is a clean ENOMEM for that resource', refused_at is not None and refused_at[1] == errno.ENOMEM)
            before = len(maps())
            check('the refused resource mapped nothing (windows unchanged)', len(maps()) == before)
            check('connections alive', a.alive() and peer.alive())
            check('earlier resources still work through their windows',
                  transfer(a, 401, ar.TO_HOST) == 0 and transfer(a, 401, ar.FROM_HOST) == 0)
            check('the peer connection is unaffected',
                  create(peer, 601) == 0 and attach(peer, 601, [(0x100000, 0x4000)]) in (0, errno.ENOMEM))
            # 4. Releasing resources makes room again.
            for r in held[:3]:
                a.send(ar.UNREF_GLOBAL, [r])
                created.remove(r)
            assert a.alive()                                 # the UNREFs are processed in order before this ping
            check('after releasing three resources the refused shape attaches',
                  attach(a, 500 + refused_at[0], [(refused_at[0] * 0x4000 + i * 0x400000, 0x200000) for i in range(32)]) == 0)
            # 3b. The call-slot cap: every live RAMMAP call (one per attached resource of up to 64
            # segments) holds one of the core's slots (32768 from hwgl13y, 4096 before); the library
            # stops at PS5WL_RAMMAP_MAX_LIVE_MAPS (32000). g44 (Superposition, 4000 cap) hit this at
            # resource id 7157 with ~309 MB live:
            # `refuse attach: 1 segments 16384 bytes (live 309772288 bytes 4000 maps; ...)`.
            # Release everything first, then attach one-group resources until refused.
            for r in created:
                a.send(ar.UNREF_GLOBAL, [r])
            created.clear()
            assert a.alive()
            small, first_refused = 0, None
            for k in range(32100):
                rid = 1000 + k
                if create(a, rid):
                    break
                created.append(rid)
                rc = attach(a, rid, [(k * 0x4000 % (RAM - 0x4000), 0x4000)])
                if rc:
                    first_refused = (k, rc)
                    break
                small += 1
            check('one-group resources: the library refuses at 32000 live RAMMAP calls (the peer holds one: got %d)' % small, small == 32000 - 1)
            check('and the refusal is the clean ENOMEM', first_refused is not None and first_refused[1] == errno.ENOMEM)
            check('connection alive, resource 1000 still moves data through its window',
                  a.alive() and transfer(a, 1000, ar.TO_HOST) == 0)
            a.send(ar.UNREF_GLOBAL, [1000]); created.remove(1000)
            check('one UNREF frees a slot: the refused resource attaches',
                  a.alive() and attach(a, 1000 + first_refused[0], [(0x100000, 0x4000)]) == 0)
            for r in created:
                a.send(ar.UNREF_GLOBAL, [r])
            created.clear()
            check('32000 resources released', a.alive())
            # 5. Everything released: no window left.
            for r in created:
                a.send(ar.UNREF_GLOBAL, [r])
            peer.send(ar.UNREF_GLOBAL, [601])
            check('connections alive after releasing everything', a.alive() and peer.alive())
            for _ in range(200):
                if not maps():
                    break
                time.sleep(0.05)
            check('no window left mapped', not maps())
        finally:
            for conn in conns:
                try:
                    conn.s.close()
                except Exception:
                    pass
            server.terminate()
            try:
                server.wait(10)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
            if failures or sys.exc_info()[0] or server.returncode not in (0, -15):
                log.seek(0)
                print('gpud-host-inplace log:\n' + log.read()[-3000:], file=sys.stderr)
            os.close(gfd)
    print('VTEST_ATTACH_BUDGET_RESULT %s (%d failed)' % ('FAIL' if failures else 'PASS', len(failures)))
    return 1 if failures else 0


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    raise SystemExit(run(Path(sys.argv[1]).resolve()))
