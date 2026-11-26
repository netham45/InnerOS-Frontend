#!/usr/bin/env python3
"""SCANOUT_DUMB_BEGIN/RUNS (zero-copy 2D scanout export) on the real gpud code.

usage: vtest-dumb-scanout.py build/gpud/host-virgl-inplace/gpud-host-inplace
Same fixture as vtest-attach-runs.py: guest RAM is a file shared with this
client; the host test's map op places the runs back to back in one window
(the PS5 compositor does that with SDK views of the donated pages). The
window must alias guest RAM (no copy), be contiguous across runs, and every
scattered/short/out-of-order request must be refused without mapping anything.
"""
import errno
import socket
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
GET_PARAM, BEGIN, RUNS, RELEASE = 15, 0x10E, 0x10F, 0x10C
PARAM_SCANOUT = 0x10A4
RAM = 64 << 20
VK_B8G8R8A8, LINEAR, DUMB_WINDOW = 44, 1, 2


def run_words(runs):
    out = []
    for off, length in runs:
        out += [off & 0xffffffff, off >> 32, length]
    return out


def pattern(seed, n):
    return bytes((seed * 131 + i * 7 + (i >> 8)) & 0xff for i in range(n))


def recv_final(conn):
    """The completing RUNS reply: 2 header words + [errno, N, handle lo, hi] + 23 descriptor words."""
    import socket
    raw = b''
    while len(raw) < 4 * 29:
        part = conn.s.recv(4 * 29 - len(raw))
        if not part:
            raise RuntimeError('vtest EOF')
        raw += part
    return struct.unpack('=29I', raw)


def maps_of(pid, name):
    return [l for l in Path('/proc/%d/maps' % pid).read_text().splitlines() if name in l]


def run(exe):
    failures = []

    def check(name, ok):
        print(('ok   ' if ok else 'FAIL ') + name, flush=True)
        if not ok:
            failures.append(name)

    with tempfile.TemporaryDirectory(prefix='winevenus-dumb-', dir=ROOT / 'build/gpud') as scratch:
        path = Path(scratch)
        guest = path / 'guest-ram'
        with open(guest, 'wb') as f:
            f.truncate(RAM)
        gfd = os.open(guest, os.O_RDWR)
        env = dict(os.environ)
        env['PS5WL_GPUD_TEST_VIRGL'] = '1'
        env['GPUD_HOST_ACQUIRE_PROBE'] = str(path / 'acquire')
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        log = open(path / 'gpud.log', 'w+')
        server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render'), str(guest)], env=env, stderr=log)
        conns = []
        memfd = None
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
            memfd = os.open('/proc/%d/mem' % server.pid, os.O_RDWR)
            a = wire.Conn(path / 'vtest', 'dumb-anchor', capset=2)
            conns.append(a)

            def call(cmd, words, n):
                a.send(cmd, words)
                return a.recv(cmd, n)

            check('GET_PARAM 0x10A4 = [valid 1, value 2] (3D + dumb)', call(GET_PARAM, [PARAM_SCANOUT], 2) == (1, 2))

            # A 1080p XRGB BO as the guest kernel allocates it: naturally aligned
            # chunks (4 MiB, 4 MiB, rest), whole 16 KiB groups.
            W, H, STRIDE, FMT = 1920, 1080, 7680, 2
            runs = [(0x400000, 0x400000), (0x1000000, 0x400000), (0x2000000, 0x20000)]
            size = STRIDE * H
            rc, hlo, hhi = call(BEGIN, [W, H, STRIDE, FMT, len(runs)], 3)
            check('BEGIN accepted, nonzero handle', rc == 0 and (hlo or hhi))
            handle = (hhi << 32) | hlo
            before = len(maps_of(server.pid, 'guest-ram'))
            a.send(RUNS, [hlo, hhi, 0, 2] + run_words(runs[:2]))
            check('first chunk answers [0] only', a.recv(RUNS, 1) == (0,))
            check('nothing mapped before the last chunk', len(maps_of(server.pid, 'guest-ram')) == before)
            a.send(RUNS, [hlo, hhi, 2, 1] + run_words(runs[2:]))
            # last chunk: [errno, N, handle lo, hi, desc(23)] -> N = 25 words after the two header words
            vals = recv_final(a)
            hdr, cmd = vals[0], vals[1]
            check('reply framing: 27 words, cmd 0x10F', (hdr, cmd) == (27, 0x10F))
            errno_, n_ = vals[2], vals[3]
            check('errno 0, N = 25', (errno_, n_) == (0, 25))
            check('handle echoed in w0,w1', (vals[5] << 32 | vals[4]) == handle)
            d = vals[6:]
            va = d[1] << 32 | d[0]
            extent = d[3] << 32 | d[2]
            check('descriptor: size/alignment/format/linear/stride/dumb-window flag',
                  d[5] == W and d[6] == H and d[4] == 0x4000 and d[11] == VK_B8G8R8A8 and d[14] == LINEAR and
                  d[17] == 1 and d[18] == STRIDE and d[22] == DUMB_WINDOW and extent >= size and va % 0x4000 == 0)
            # The window aliases guest RAM, contiguous across the three runs.
            pat = pattern(5, 0x40)
            for i, (off, ln) in enumerate(runs):
                os.pwrite(gfd, pattern(i + 1, 0x40), off)
                os.pwrite(gfd, pattern(i + 7, 0x40), off + ln - 0x40)
            starts = [0, 0x400000, 0x800000]
            ok = True
            for i, (off, ln) in enumerate(runs):
                ok &= os.pread(memfd, 0x40, va + starts[i]) == pattern(i + 1, 0x40)
                ok &= os.pread(memfd, 0x40, va + starts[i] + ln - 0x40) == pattern(i + 7, 0x40)
            check('window shows the three guest runs back to back (reads see guest writes)', ok)
            os.pwrite(memfd, pat, va + 0x400000 + 0x1000)
            check('a write through the window lands in the guest file (no copy)',
                  os.pread(gfd, 0x40, 0x1000000 + 0x1000) == pat)

            # Refusals mapped nothing and keep the connection.
            maps = len(maps_of(server.pid, 'guest-ram'))
            check('BEGIN with stride below width*4 refused', call(BEGIN, [W, H, 100, FMT, 1], 1) == (errno.EINVAL,))
            check('BEGIN with an unsupported format refused', call(BEGIN, [W, H, STRIDE, 99, 1], 1) == (errno.EINVAL,))
            rc, h2lo, h2hi = call(BEGIN, [W, H, STRIDE, FMT, 1], 3)
            a.send(RUNS, [h2lo, h2hi, 0, 1] + run_words([(0x500100, 0x400000)]))  # scattered 4 KiB-class offset
            check('unaligned run (scattered pages) refused', a.recv(RUNS, 1) == (errno.EINVAL,))
            check('connection alive', a.alive())
            rc, h3lo, h3hi = call(BEGIN, [W, H, STRIDE, FMT, 2], 3)
            a.send(RUNS, [h3lo, h3hi, 1, 1] + run_words([(0x500000, 0x400000)]))
            check('out-of-order chunk refused', a.recv(RUNS, 1) == (errno.EINVAL,))
            rc, h4lo, h4hi = call(BEGIN, [W, H, STRIDE, FMT, 1], 3)
            a.send(RUNS, [h4lo, h4hi, 0, 1] + run_words([(0x500000, 0x100000)]))  # too short for the BO
            check('too few bytes for the BO refused (never a partial image)', a.recv(RUNS, 1) == (errno.EINVAL,))
            rc, h5lo, h5hi = call(BEGIN, [W, H, STRIDE, FMT, 1], 3)
            a.send(RUNS, [h5lo, h5hi, 0, 1] + run_words([(RAM - 0x4000, 0x900000)]))
            check('run beyond guest RAM refused', a.recv(RUNS, 1) == (errno.EINVAL,))
            a.send(RUNS, [0x1234, 0, 0, 1] + run_words([(0x500000, 0x900000)]))
            check('unknown handle refused', a.recv(RUNS, 1) == (errno.ENOENT,))
            check('refusals mapped nothing', len(maps_of(server.pid, 'guest-ram')) == maps)
            check('connection alive after refusals', a.alive())

            # RELEASE: the core's reference drops, no compositor holds it: window unmapped.
            check('RELEASE of an unknown handle -> ENOENT', call(RELEASE, [0x77, 0], 1) == (errno.ENOENT,))
            check('RELEASE accepted', call(RELEASE, [hlo, hhi], 1) == (0,))
            for _ in range(100):
                if not maps_of(server.pid, 'guest-ram'):
                    break
                time.sleep(0.05)
            check('window unmapped after the last reference', not maps_of(server.pid, 'guest-ram'))
            check('second RELEASE -> ENOENT', call(RELEASE, [hlo, hhi], 1) == (errno.ENOENT,))
            check('guest RAM keeps the data', os.pread(gfd, 0x40, 0x1000000 + 0x1000) == pat)

            # The compositor's side (in-process ticket API): acquire needs the EXACT live
            # descriptor, shows gpud's window, and pins it past the core's RELEASE.
            rc, qlo, qhi = call(BEGIN, [W, H, STRIDE, FMT, 1], 3)
            a.send(RUNS, [qlo, qhi, 0, 1] + run_words([(0x3000000, 0x900000)]))
            qv = recv_final(a)
            qh, qd = (qhi << 32) | qlo, qv[6:]
            check('second scanout live', qv[2] == 0 and len(maps_of(server.pid, 'guest-ram')) == 1)
            for _ in range(100):
                if (path / 'acquire').exists():
                    break
                time.sleep(0.05)
            acq = socket.socket(socket.AF_UNIX)
            acq.connect(str(path / 'acquire'))

            def acquire(handle, desc):
                acq.sendall(b'A' + struct.pack('=Q23I', handle, *desc))
                status, va, nbytes, slot = struct.unpack('=iQQI', acq.recv(24, socket.MSG_WAITALL))
                return status, va, nbytes, slot

            bad_desc = list(qd)
            bad_desc[5] += 1
            check('acquire with a forged descriptor refused EACCES', acquire(qh, bad_desc)[0] == errno.EACCES)
            check('acquire of an unknown handle refused ENOENT', acquire(0x99990002, qd)[0] == errno.ENOENT)
            # The compositor's acquire must WAIT for a momentarily busy registry, never fail
            # (g43/g44: a trylock failed with EAGAIN=35 while gpud registered/reaped scanouts,
            # the image was failed for good, the guest's flush got 0x1200, io_err rose).
            acq.sendall(b'H' + struct.pack('=I', 300))
            check('registry lock held by another thread', struct.unpack('=i', acq.recv(4, socket.MSG_WAITALL)) == (0,))
            t0 = time.monotonic()
            status, va, nbytes, slot = acquire(qh, qd)
            waited = time.monotonic() - t0
            check('acquire under contention waits (%.0f ms) and succeeds, never EAGAIN' % (waited * 1000),
                  status == 0 and waited >= 0.2)
            check('acquire with the live descriptor succeeds and names gpud\'s window',
                  status == 0 and va == (qd[1] << 32 | qd[0]) and nbytes == (qd[3] << 32 | qd[2]))
            check('RELEASE by the core while the compositor holds a ticket', call(RELEASE, [qlo, qhi], 1) == (0,))
            time.sleep(0.3)
            check('window stays mapped while the compositor holds its ticket', len(maps_of(server.pid, 'guest-ram')) == 1)
            check('a released handle can no longer be acquired', acquire(qh, qd)[0] == errno.EACCES)
            acq.sendall(b'R' + struct.pack('=I', slot))
            check('ticket released', struct.unpack('=i', acq.recv(4, socket.MSG_WAITALL)) == (0,))
            for _ in range(100):
                if not maps_of(server.pid, 'guest-ram'):
                    break
                time.sleep(0.05)
            check('window unmapped once both references are gone', not maps_of(server.pid, 'guest-ram'))
            acq.close()

            # A peer that vanishes with a live scanout and half-built ones owns nothing afterwards.
            b = wire.Conn(path / 'vtest', 'dumb-peer', capset=2)
            conns.append(b)
            b.send(BEGIN, [W, H, STRIDE, FMT, 1]); rc, plo, phi = b.recv(BEGIN, 3)
            b.send(RUNS, [plo, phi, 0, 1] + run_words([(0x3000000, 0x900000)]))
            check('peer scanout live', recv_final(b)[2] == 0 and len(maps_of(server.pid, 'guest-ram')) == 1)
            b.send(BEGIN, [W, H, STRIDE, FMT, 3]); b.recv(BEGIN, 3)   # half-built
            b.s.close()
            for _ in range(100):
                if not maps_of(server.pid, 'guest-ram'):
                    break
                time.sleep(0.05)
            check('peer EOF releases its window (no compositor reference)', not maps_of(server.pid, 'guest-ram'))
            check('anchor connection unaffected', a.alive())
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
            if memfd is not None:
                os.close(memfd)
            os.close(gfd)
    print('VTEST_DUMB_SCANOUT_RESULT %s (%d failed)' % ('FAIL' if failures else 'PASS', len(failures)))
    return 1 if failures else 0


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    raise SystemExit(run(Path(sys.argv[1]).resolve()))
