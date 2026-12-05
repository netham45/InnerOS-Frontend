#!/usr/bin/env python3
"""One guest resource, several guest contexts: the host object is ONE (real gpud + vrend + RAMMAP windows).

usage: vtest-shared-resource.py build/gpud/host-virgl-inplace/gpud-host-inplace
What the guest does when KWin imports a window pixmap (DRI3 fd -> same-device prime import) is: no new virtio
resource; the kernel returns the existing GEM, and the importing context issues ctx_attach_resource of the SAME
resource id. The core forwards that as RESOURCE_ATTACH_GLOBAL on the importer's connection. This test drives exactly
that: connection A (the writer: the app / Xorg) creates a texture and writes pixels; connection B (KWin) attaches the
same id and reads the texture back; every write by either side must be visible to the other, live (not a snapshot at
attach time), and a context that attaches AFTER the writer rendered sees the pixels (no UNDEFINED-layout discard).
Writes/reads go through vrend's own texture transfers in each context's GL context.
Host software GL is only the native fixture renderer, never guest acceptance.
"""
import errno
import importlib.util
import os
from pathlib import Path
import subprocess
import socket
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('vtest_import', Path(__file__).with_name('vtest-import.py'))
wire = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wire)
spec2 = importlib.util.spec_from_file_location('vtest_attach_runs', Path(__file__).with_name('vtest-attach-runs.py'))
ar = importlib.util.module_from_spec(spec2)
spec2.loader.exec_module(ar)
SUBMIT_CMD, CREATE, ATTACH_GLOBAL, ATTACH_RUNS, GET_STATUS, GET_PARAM = 6, 0x102, 0x101, 0x10A, 0x109, 15
CCMD_COPY_TRANSFER3D = 45
CCMD_CREATE_OBJECT, CCMD_SET_FRAMEBUFFER, CCMD_CLEAR = 1, 5, 7
OBJECT_SURFACE = 8
TEX_TO_HOST, TEX_FROM_HOST = 0, 3
W = H = 16
BYTES = W * H * 4


def run(exe):
    failures = []

    def check(name, ok):
        print(('ok   ' if ok else 'FAIL ') + name, flush=True)
        if not ok:
            failures.append(name)

    with tempfile.TemporaryDirectory(prefix='winevenus-shared-res-', dir=ROOT / 'build/gpud') as scratch:
        path = Path(scratch)
        guest = path / 'guest-ram'
        with open(guest, 'wb') as f:
            f.truncate(ar.RAM)
        gfd = os.open(guest, os.O_RDWR)
        put = lambda off, data: os.pwrite(gfd, data, off)
        get = lambda off, n: os.pread(gfd, n, off)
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
                    log.seek(0)
                    raise RuntimeError('gpud exited before ready: ' + log.read())
                time.sleep(0.05)
            else:
                raise RuntimeError('gpud did not arm RAMMAP within 10 seconds')
            a = wire.Conn(path / 'vtest', 'writer-ctx', capset=2)
            b = wire.Conn(path / 'vtest', 'kwin-ctx', capset=2)
            conns += [a, b]

            def submit(conn, words):
                conn.send(SUBMIT_CMD, words)
                conn.send(GET_STATUS)
                return conn.recv(GET_STATUS, 1)[0]

            def copy(conn, tex, stg, direction):
                words = [tex, 0, 0, W * 4, 0, 0, 0, 0, W, H, 1, stg, 0]
                return submit(conn, [ar.cmd0(CCMD_COPY_TRANSFER3D, 14)] + words + [direction])

            tex, stg_a, stg_b = 301, 302, 303
            tex_runs = [(0x400000, 0x200), (0x500600, 0x200)]
            a_runs = [(0x200000, 0x200), (0x300200, 0x200)]
            b_runs = [(0x600000, 0x200), (0x700200, 0x200)]
            check('texture created by the writer (guest resource, one id)',
                  ar.status(a, CREATE, [tex, 2, 67, (1 << 1) | (1 << 3), W, H, 1, 1, 0, 0, 0]) == 0)
            check('texture backing attached', ar.status(a, ATTACH_RUNS, [tex, 2, 0, 2] + ar.run_words(tex_runs)) == 0)
            check('writer staging buffer created', ar.status(a, CREATE, [stg_a, 0, 64, 16, BYTES, 1, 1, 1, 0, 0, 0]) == 0)
            check('writer staging backing attached', ar.status(a, ATTACH_RUNS, [stg_a, 2, 0, 2] + ar.run_words(a_runs)) == 0)
            p1 = ar.pattern(11, BYTES)
            put(0x200000, p1[:0x200])
            put(0x300200, p1[0x200:])
            check('writer renders pixels into the texture (TO_HOST in its context)', copy(a, tex, stg_a, TEX_TO_HOST) == 0)

            # KWin imports AFTER the writer rendered: same id, attach only.
            check('KWin ctx attaches the SAME resource id (no new resource)', ar.status(b, ATTACH_GLOBAL, [tex]) == 0)
            check('attaching the same id twice on one context is refused',
                  ar.status(b, ATTACH_GLOBAL, [tex]) == errno.EEXIST)
            check('KWin cannot create a second resource under the writer\'s id (no alias object)',
                  ar.status(b, CREATE, [tex, 2, 67, (1 << 1) | (1 << 3), W, H, 1, 1, 0, 0, 0]) == errno.EEXIST)
            check('reader staging buffer created', ar.status(b, CREATE, [stg_b, 0, 64, 16, BYTES, 1, 1, 1, 0, 0, 0]) == 0)
            check('reader staging backing attached', ar.status(b, ATTACH_RUNS, [stg_b, 2, 0, 2] + ar.run_words(b_runs)) == 0)
            put(0x600000, b'\0' * 0x200)
            put(0x700200, b'\0' * 0x200)
            check('reader reads the texture in ITS context (FROM_HOST)', copy(b, tex, stg_b, TEX_FROM_HOST) == 0)
            check('KWin ctx sees the pixels the writer rendered before it attached (not black, not discarded)',
                  get(0x600000, 0x200) + get(0x700200, 0x200) == p1)

            # live: the writer renders again, the reader (already attached) sees the new frame
            p2 = ar.pattern(12, BYTES)
            put(0x200000, p2[:0x200])
            put(0x300200, p2[0x200:])
            check('writer renders a second frame', copy(a, tex, stg_a, TEX_TO_HOST) == 0)
            put(0x600000, b'\0' * 0x200)
            put(0x700200, b'\0' * 0x200)
            check('reader read of frame 2', copy(b, tex, stg_b, TEX_FROM_HOST) == 0)
            check('KWin ctx sees frame 2 live', get(0x600000, 0x200) + get(0x700200, 0x200) == p2)

            # and the other direction: the reader's context writes, the writer's context reads it
            p3 = ar.pattern(13, BYTES)
            put(0x600000, p3[:0x200])
            put(0x700200, p3[0x200:])
            check('KWin ctx writes the texture', copy(b, tex, stg_b, TEX_TO_HOST) == 0)
            put(0x200000, b'\0' * 0x200)
            put(0x300200, b'\0' * 0x200)
            check('writer ctx reads it back', copy(a, tex, stg_a, TEX_FROM_HOST) == 0)
            check('writer ctx sees KWin ctx\'s write (one host object)',
                  get(0x200000, 0x200) + get(0x300200, 0x200) == p3)

            # Persistently bind the shared texture in B. Tear down A and
            # return to B without recreating or rebinding its framebuffer.
            surface = 7
            bind = [ar.cmd0(CCMD_CREATE_OBJECT, 5) | (OBJECT_SURFACE << 8),
                    surface, tex, 67, 0, 0, ar.cmd0(CCMD_SET_FRAMEBUFFER, 3), 1, 0, surface]
            check('reader binds the shared texture as a framebuffer', submit(b, bind) == 0)
            a.s.shutdown(socket.SHUT_WR)
            check('writer context torn down', a.s.recv(1) == b'')
            a.s.close()
            conns.remove(a)
            put(0x600000, b'\0' * 0x200)
            put(0x700200, b'\0' * 0x200)
            check('resource outlives the writer context (reader still reads it)',
                  copy(b, tex, stg_b, TEX_FROM_HOST) == 0 and get(0x600000, 0x200) + get(0x700200, 0x200) == p3)
            clear_color0 = 1 << 2
            one = 0x3f800000  # IEEE-754 1.0 (R/A channels)
            clear = [ar.cmd0(CCMD_CLEAR, 8), clear_color0, one, 0, 0, one, 0, 0, 0]
            check('reader clears its persistent framebuffer after writer teardown', submit(b, clear) == 0)
            check('persistent framebuffer writes still target the pinned shared texture',
                  copy(b, tex, stg_b, TEX_FROM_HOST) == 0 and
                  get(0x600000, 0x200) + get(0x700200, 0x200) == b'\xff\x00\x00\xff' * (W * H))
            check('server alive', server.poll() is None)
        finally:
            for c in conns:
                try:
                    c.s.close()
                except Exception:
                    pass
            server.terminate()
            try:
                server.wait(5)
            except subprocess.TimeoutExpired:
                server.kill()
            os.close(gfd)
    print('VTEST_SHARED_RESOURCE_RESULT %s (%d failed)' % ('PASS' if not failures else 'FAIL', len(failures)))
    return 1 if failures else 0


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    raise SystemExit(run(Path(sys.argv[1]).resolve()))
