#!/usr/bin/env python3
"""ATTACH_RUNS end to end on the real gpud code, RAMMAP library and vrend.

usage: vtest-attach-runs.py build/gpud/host-virgl-inplace/gpud-host-inplace
The gpud is the console's vtest.c (PS5WL_GPUD_INPLACE_TEST) with the real
compositor RAMMAP adapter and library over a fake core; guest RAM is a file
shared with this client, so every borrowed-iov window IS guest memory. The
requests carry the exact words the core sends: [id, TOTAL, START, n] + runs.
Host software GL is only the native fixture renderer, never guest acceptance.
"""
import errno
import importlib.util
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('vtest_import', Path(__file__).with_name('vtest-import.py'))
wire = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wire)
GET_PARAM, SUBMIT_CMD, CREATE, UNREF_GLOBAL, ATTACH_RUNS, GET_STATUS = 15, 6, 0x102, wire.RES_UNREF, 0x10A, 0x109
PARAM_ATTACH_RUNS = 0x10A1
RAM = 1 << 30  # sparse guest RAM: enough separation for 64 MiB of isolated 4 KiB runs
CCMD_TRANSFER3D, CCMD_COPY_TRANSFER3D = 43, 45
TO_HOST, FROM_HOST = 1, 2


def cmd0(op, length):
    return op | (length << 16)


def status(conn, cmd, words):
    conn.send(cmd, words)
    return conn.recv(cmd, 1)[0]


def run_words(runs):
    out = []
    for off, length in runs:
        out += [off & 0xffffffff, off >> 32, length]
    return out


def pattern(seed, n):
    return bytes((seed * 131 + i * 7 + (i >> 8)) & 0xff for i in range(n))


def mappings_of(pid, name):
    return sum(1 for line in Path('/proc/%d/maps' % pid).read_text().splitlines() if name in line)


def run(exe):
    failures = []

    def check(name, ok):
        print(('ok   ' if ok else 'FAIL ') + name, flush=True)
        if not ok:
            failures.append(name)

    with tempfile.TemporaryDirectory(prefix='winevenus-attach-runs-', dir=ROOT / 'build/gpud') as scratch:
        path = Path(scratch)
        guest = path / 'guest-ram'
        with open(guest, 'wb') as f:
            f.truncate(RAM)
        gfd = os.open(guest, os.O_RDWR)

        def put(off, data):
            os.pwrite(gfd, data, off)

        def get(off, n):
            return os.pread(gfd, n, off)

        env = dict(os.environ)
        env['PS5WL_GPUD_TEST_VIRGL'] = '1'
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        log = open(path / 'gpud.log', 'w+')
        server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render'), str(guest)],
                                  env=env, stderr=log)
        conns = []
        try:
            for _ in range(200):
                log.seek(0)
                if 'gpud inplace ready' in log.read():
                    break
                if server.poll() is not None:
                    log.seek(0)
                    raise RuntimeError('gpud exited before ready: ' + log.read())
                time.sleep(0.05)
            else:
                raise RuntimeError('gpud did not arm RAMMAP within 10 seconds')
            a = wire.Conn(path / 'vtest', 'attach-runs-anchor', capset=2)
            conns.append(a)
            a.send(GET_PARAM, [PARAM_ATTACH_RUNS])
            check('GET_PARAM 0x10A1 answers valid=1 value=1 (self-test passed, armed)',
                  a.recv(GET_PARAM, 2) == (1, 1))

            def submit(conn, words):
                conn.send(SUBMIT_CMD, words)
                conn.send(GET_STATUS)
                return conn.recv(GET_STATUS, 1)[0]

            # g37's first 3D resources: one 4096 B run, then a scattered one. The
            # offsets are NOT 16 KiB aligned: the library widens each run to the 4 KiB pages it touches.
            rid1, runs1 = 101, [(0x21800, 0x1000)]
            size1 = 0x1000
            check('buffer resource created', status(a, CREATE, [rid1, 0, 64, 16, size1, 1, 1, 1, 0, 0, 0]) == 0)
            before = mappings_of(server.pid, 'guest-ram')
            check('ATTACH_RUNS 1 run: [id, total=1, start=0, n=1] accepted',
                  status(a, ATTACH_RUNS, [rid1, 1, 0, 1] + run_words(runs1)) == 0)
            check('the run is mapped (a window now aliases guest RAM)',
                  mappings_of(server.pid, 'guest-ram') > before)
            # vrend reads the guest page through the borrowed iov (TO_HOST) and
            # writes it back through the same iov (FROM_HOST).
            p1 = pattern(1, size1)
            put(0x21800, p1)
            xfer = [rid1, 0, 0, 0, 0, 0, 0, 0, size1, 1, 1, 0]
            check('TRANSFER3D TO_HOST consumed',
                  submit(a, [cmd0(CCMD_TRANSFER3D, 13)] + xfer + [TO_HOST]) == 0)
            put(0x21800, b'\0' * size1)
            check('TRANSFER3D FROM_HOST consumed',
                  submit(a, [cmd0(CCMD_TRANSFER3D, 13)] + xfer + [FROM_HOST]) == 0)
            check('vrend wrote the data back INTO guest RAM through the window (no copy)',
                  get(0x21800, size1) == p1)

            # Scattered resource in 3 chunks of 1 run (start index advances).
            rid2 = 102
            runs2 = [(0x100000, 0x4000), (0x30400, 0x800), (0x7ff000, 0x2000)]
            size2 = sum(n for _, n in runs2)
            check('second buffer created', status(a, CREATE, [rid2, 0, 64, 16, size2, 1, 1, 1, 0, 0, 0]) == 0)
            for i, run_ in enumerate(runs2):
                rc = status(a, ATTACH_RUNS, [rid2, len(runs2), i, 1] + run_words([run_]))
                check('chunk %d/%d [id, total=3, start=%d, n=1] -> %d' % (i + 1, len(runs2), i, rc), rc == 0)
            data2 = pattern(2, size2)
            pos = 0
            for off, n in runs2:
                put(off, data2[pos:pos + n])
                pos += n
            xfer2 = [rid2, 0, 0, 0, 0, 0, 0, 0, size2, 1, 1, 0]
            check('scattered TO_HOST consumed', submit(a, [cmd0(CCMD_TRANSFER3D, 13)] + xfer2 + [TO_HOST]) == 0)
            for off, n in runs2:
                put(off, b'\0' * n)
            check('scattered FROM_HOST consumed', submit(a, [cmd0(CCMD_TRANSFER3D, 13)] + xfer2 + [FROM_HOST]) == 0)
            pos, ok = 0, True
            for off, n in runs2:
                ok &= get(off, n) == data2[pos:pos + n]
                pos += n
            check('scattered resource round-trips through 3 borrowed windows', ok)

            # A resource with 16384 isolated 4 KiB pages (64 MiB of backing)
            # crosses the old 8192-segment limit and needs 256 RAMMAP calls.
            large, pages = 106, (64 << 20) // 4096
            check('64 MiB fragmented buffer created',
                  status(a, CREATE, [large, 0, 64, 16, 64 << 20, 1, 1, 1, 0, 0, 0]) == 0)
            for start in range(0, pages, 128):
                chunk = [(0x1000000 + i * 0x8000, 4096)
                         for i in range(start, min(start + 128, pages))]
                rc = status(a, ATTACH_RUNS,
                            [large, pages, start, len(chunk)] + run_words(chunk))
                if rc:
                    break
            check('64 MiB fragmented ATTACH_RUNS completes', rc == 0)
            if rc == 0:
                put(0x1000000, b'\x31')
                put(0x1000000 + (pages - 1) * 0x8000, b'\x62')
                a.send(UNREF_GLOBAL, [large])
                check('fragmented resource guest pages survive UNREF',
                      get(0x1000000, 1) == b'\x31' and
                      get(0x1000000 + (pages - 1) * 0x8000, 1) == b'\x62')

            # The core's COPY_TRANSFER3D: GL texture <-> separate staging buffer
            # whose backing is guest RAM.
            tex, stg = 103, 104
            w = h = 16
            stg_runs = [(0x200000, 0x200), (0x300200, 0x200)]
            check('GL texture created',
                  status(a, CREATE, [tex, 2, 67, (1 << 1) | (1 << 3), w, h, 1, 1, 0, 0, 0]) == 0)
            # vrend's FROM_HOST copy requires the GL resource itself to carry an iov
            # (every guest resource with backing does), so it is attached too.
            tex_runs = [(0x400000, 0x200), (0x500600, 0x200)]
            check('texture ATTACH_RUNS (2 runs)',
                  status(a, ATTACH_RUNS, [tex, 2, 0, 2] + run_words(tex_runs)) == 0)
            check('staging buffer created',
                  status(a, CREATE, [stg, 0, 64, 16, w * h * 4, 1, 1, 1, 0, 0, 0]) == 0)
            check('staging ATTACH_RUNS (2 runs)',
                  status(a, ATTACH_RUNS, [stg, 2, 0, 2] + run_words(stg_runs)) == 0)
            pix = pattern(3, w * h * 4)
            put(0x200000, pix[:0x200])
            put(0x300200, pix[0x200:])
            copy = [tex, 0, 0, w * 4, 0, 0, 0, 0, w, h, 1, stg, 0]
            check('COPY_TRANSFER3D TO_HOST (staging iov -> GL texture)',
                  submit(a, [cmd0(CCMD_COPY_TRANSFER3D, 14)] + copy + [0]) == 0)
            put(0x200000, b'\0' * 0x200)
            put(0x300200, b'\0' * 0x200)
            check('COPY_TRANSFER3D FROM_HOST (GL texture -> staging iov)',
                  submit(a, [cmd0(CCMD_COPY_TRANSFER3D, 14)] + copy + [3]) == 0)
            check('texture pixels came back into guest RAM through the windows',
                  get(0x200000, 0x200) + get(0x300200, 0x200) == pix)

            # Refusals are resource-scoped: the connection survives, nothing maps.
            rid3 = 105
            check('refusal fixture created', status(a, CREATE, [rid3, 0, 64, 16, 0x1000, 1, 1, 1, 0, 0, 0]) == 0)
            maps = mappings_of(server.pid, 'guest-ram')
            check('swapped total/start words (the g37 bug) refused EINVAL',
                  status(a, ATTACH_RUNS, [rid3, 0, 1, 1] + run_words([(0x400000, 0x1000)])) == errno.EINVAL)
            check('more than 1 GiB / 4 KiB runs refused before allocation',
                  status(a, ATTACH_RUNS, [rid3, (1 << 30) // 4096 + 1, 0, 1] +
                         run_words([(0x400000, 0x1000)])) == errno.EINVAL)

            check('malformed run count exceeds backing-page budget',
                  status(a, ATTACH_RUNS, [rid3, 3, 0, 3] +
                         run_words([(0x400000, 1), (0x500000, 1), (0x600000, 1)])) == errno.E2BIG)

            check('run beyond guest RAM refused EINVAL',
                  status(a, ATTACH_RUNS, [rid3, 1, 0, 1] + run_words([(RAM - 0x800, 0x1000)])) == errno.EINVAL)
            check('unknown resource refused ENOENT',
                  status(a, ATTACH_RUNS, [999, 1, 0, 1] + run_words([(0x400000, 0x1000)])) == errno.ENOENT)
            check('out-of-order chunk refused EINVAL',
                  status(a, ATTACH_RUNS, [rid3, 2, 1, 1] + run_words([(0x400000, 0x1000)])) == errno.EINVAL)
            check('refusals mapped nothing', mappings_of(server.pid, 'guest-ram') == maps)
            check('attached resource cannot be attached twice',
                  status(a, ATTACH_RUNS, [rid1, 1, 0, 1] + run_words(runs1)) == errno.EINVAL)
            check('connection alive after resource-scoped refusals', a.alive())

            # UNREF unmaps every window; guest pages stay intact.
            for rid in (rid1, rid2, tex, stg, rid3):
                a.send(UNREF_GLOBAL, [rid])
            check('connection alive after UNREF', a.alive())
            check('every window unmapped after the last UNREF',
                  mappings_of(server.pid, 'guest-ram') == 0)
            check('guest RAM keeps the data after UNREF', get(0x21800, size1) == p1)
        finally:
            for conn in conns:
                conn.s.close()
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
    print('VTEST_ATTACH_RUNS_RESULT %s (%d failed)' % ('FAIL' if failures else 'PASS', len(failures)))
    return 1 if failures else 0


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    raise SystemExit(run(Path(sys.argv[1]).resolve()))
