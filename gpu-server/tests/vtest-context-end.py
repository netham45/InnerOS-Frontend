#!/usr/bin/env python3
"""A program that ends while the GPU is busy with another one's work keeps nobody from submitting (Mesa patch 0212: Zink waited for the whole GPU
queue with the queue's lock held).

usage: vtest-context-end.py path/to/gpud-host

Then a context that ends is the one that deletes a buffer another context's queued draws still read: its memory must stay until those are done
(gpud-host dies otherwise).

One connection queues seconds of copies, another one that has drawn closes, and a third goes on submitting: each of its submits must be answered
long before the copies are done.  The host GL is Zink over lavapipe (VK_DRIVER_FILES); LD_LIBRARY_PATH selects the patched Mesa.
"""
import importlib.util
import os
from pathlib import Path
import select
import shutil
import subprocess
import sys
import tempfile
import time

spec = importlib.util.spec_from_file_location('vtest_import', Path(__file__).with_name('vtest-import.py'))
wire = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wire)
CREATE, GET_STATUS, SYNC_CREATE, SYNC_WAIT, SUBMIT2 = 0x102, 0x109, 19, 23, 24
RESOURCE_COPY_REGION = 17
ATTACH_GLOBAL = 0x101
spec2 = importlib.util.spec_from_file_location('vtest_gl_draw', Path(__file__).with_name('vtest-gl-draw.py'))
gl = importlib.util.module_from_spec(spec2)
spec2.loader.exec_module(gl)
W, H = 3840, 2160
VERTICES = 8 << 20    # bytes: a buffer this big has memory of its own


def main():
    exe = Path(sys.argv[1]).resolve()
    tmp = Path(tempfile.mkdtemp(prefix='vtest-context-end-', dir=os.environ.get('TMPDIR', '.')))
    env = dict(os.environ, PS5WL_GPUD_TEST_VIRGL='1')
    env.setdefault('EGL_PLATFORM', 'surfaceless')
    log = open(tmp / 'log', 'w+')
    server = subprocess.Popen([str(exe), str(tmp / 'vtest'), str(tmp / 'render')], env=env, stderr=log)
    passed = False
    try:
        for _ in range(200):
            if (tmp / 'vtest').exists():
                break
            if server.poll() is not None:
                raise RuntimeError('gpud-host exited')
            time.sleep(0.05)

        def context(name, ident, w, h):
            """A connection with two textures of its own, and the command that copies one to the other."""
            conn = wire.Conn(tmp / 'vtest', name, capset=2)
            for n in (ident, ident + 1):
                conn.send(CREATE, [n, 2, 67, 0xa, w, h, 1, 1, 0, 0, 0])
                assert conn.recv(CREATE, 1) == (0,)
            return conn, [RESOURCE_COPY_REGION | 13 << 16, ident + 1, 0, 0, 0, 0, ident, 0, 0, 0, 0, w, h, 1]

        def submit(conn, words):
            """Submits with a fence, which flushes; returns the fence's sync point."""
            conn.send(SYNC_CREATE, [0, 0])
            sid, = conn.recv(SYNC_CREATE, 1)
            conn.send(SUBMIT2, [1, 1, 9, len(words), 9 + len(words), 1, 0, 0, 0] + words + [sid, 1, 0])
            conn.send(GET_STATUS)
            assert conn.recv(GET_STATUS, 1) == (0,)
            return sid

        def fence(conn, sid, ms=60000):
            conn.send(SYNC_WAIT, [0, ms, sid, 1, 0])
            conn.recv(SYNC_WAIT, 0)
            return conn.recv_fd()

        def finish(conn, sid):
            fd = fence(conn, sid)
            assert select.select([fd], [], [], 60)[0], 'the GPU work never ended'
            os.close(fd)

        load, big = context('load', 100, W, H)
        ends, small = context('ends', 200, 64, 64)
        other, tiny = context('other', 300, 64, 64)
        for conn, words in ((ends, small), (other, tiny)):
            finish(conn, submit(conn, words))
        start = time.monotonic()
        finish(load, submit(load, big * 16))
        runs = int(6 / max(time.monotonic() - start, 0.001) * 16 / 4)    # some seconds, in submits of four: lavapipe holds a lock of its own for each
        for _ in range(min(max(runs, 8), 2000)):
            last = submit(load, big * 4)
        busy = fence(load, last)
        start = time.monotonic()
        ends.s.close()
        slowest = 0.0
        while time.monotonic() - start < 1.5 and not select.select([busy], [], [], 0)[0]:
            t = time.monotonic()
            submit(other, tiny)
            slowest = max(slowest, time.monotonic() - t)
            time.sleep(0.01)
        idle = not select.select([busy], [], [], 60)[0]
        assert not idle, 'the GPU work never ended'
        total = time.monotonic() - start
        os.close(busy)

        # A buffer another program draws from and no longer has bound, deleted by the context that ends: it has the last hold on it, in Zink too.
        def drawer(name, ident, size, buffer=None):
            """A connection set up to draw a size x size quad from a big vertex buffer of its own, or the one with this id.  Returns it, and the draw."""
            conn = wire.Conn(tmp / 'vtest', name, capset=2)
            rt, own, spare = range(ident, ident + 3)
            for res, args in ((rt, [2, gl.FORMAT_B8G8R8A8, 0xa, size, size]), (own, [0, gl.FORMAT_R8, 1 << 4, VERTICES, 1]),
                              (spare, [0, gl.FORMAT_R8, 1 << 4, 64, 1])):
                conn.send(CREATE, [res] + args + [1, 1, 0, 0, 0])
                assert conn.recv(CREATE, 1) == (0,)
            if buffer:
                conn.send(ATTACH_GLOBAL, [buffer])
                assert conn.recv(ATTACH_GLOBAL, 1) == (0,)
                return conn, None
            quad = [gl.f(v) for v in (-1, -1, 0, 1, 1, -1, 0, 1, -1, 1, 0, 1, 1, 1, 0, 1)]
            half = gl.f(size / 2)
            words = (gl.cmd(gl.CREATE_OBJECT, gl.OBJ_SURFACE, [1, rt, gl.FORMAT_B8G8R8A8, 0, 0]) +
                     gl.cmd(gl.CREATE_OBJECT, gl.OBJ_BLEND, [2, 0, 0, 0xf << 27] + [0] * 7) +
                     gl.cmd(gl.CREATE_OBJECT, gl.OBJ_DSA, [3, 0, 0, 0, 0]) +
                     gl.cmd(gl.CREATE_OBJECT, gl.OBJ_RASTERIZER, [4, 1 << 1 | 1 << 29, gl.f(1), 0, 0, gl.f(1), 0, 0, 0]) +
                     gl.cmd(gl.CREATE_OBJECT, gl.OBJ_VERTEX_ELEMENTS, [5, 0, 0, 0, gl.FORMAT_R32G32B32A32_FLOAT]) +
                     gl.cmd(gl.BIND_OBJECT, gl.OBJ_BLEND, [2]) + gl.cmd(gl.BIND_OBJECT, gl.OBJ_DSA, [3]) +
                     gl.cmd(gl.BIND_OBJECT, gl.OBJ_RASTERIZER, [4]) + gl.cmd(gl.BIND_OBJECT, gl.OBJ_VERTEX_ELEMENTS, [5]) +
                     gl.cmd(gl.SET_FRAMEBUFFER, 0, [1, 0, 1]) + gl.cmd(gl.SET_VIEWPORT, 0, [0, half, half, gl.f(0.5), half, half, gl.f(0.5)]) +
                     gl.cmd(gl.INLINE_WRITE, 0, [own, 0, 0, 0, 0, 0, 0, 0, 64, 1, 1] + quad) +
                     gl.cmd(gl.INLINE_WRITE, 0, [spare, 0, 0, 0, 0, 0, 0, 0, 64, 1, 1] + quad) +
                     gl.cmd(gl.SET_VERTEX_BUFFERS, 0, [16, 0, own]) + gl.shader(20, 0, gl.VS) + gl.cmd(gl.BIND_SHADER, 0, [20, 0]) +
                     gl.shader(21, 1, gl.fs((1.0, 0.0, 0.0, 1.0))) + gl.cmd(gl.BIND_SHADER, 0, [21, 1]))
            draw = gl.cmd(gl.DRAW_VBO, 0, [0, 4, 5, 0, 1, 0, 0, 0, 0, 0, 3, 0])
            finish(conn, submit(conn, words + draw))
            return conn, draw

        reads, draw = drawer('reads', 400, 2048)
        holds, _ = drawer('holds', 500, 16, buffer=401)
        finish(holds, submit(holds, gl.cmd(gl.SET_VERTEX_BUFFERS, 0, [16, 0, 401])))    # bound for the guest, never drawn from
        finish(reads, submit(reads, draw * 16))    # warm up: the run below is timed
        start = time.monotonic()
        finish(reads, submit(reads, draw * 16))
        runs = int(8 / max(time.monotonic() - start, 0.001) * 16 / 4)
        for _ in range(min(max(runs, 8), 2000)):
            submit(reads, draw * 4)
        last = submit(reads, gl.cmd(gl.SET_VERTEX_BUFFERS, 0, [16, 0, 402]) + draw)
        busy = fence(reads, last)
        reads.send(wire.RES_UNREF, [401])
        holds.send(wire.RES_UNREF, [401])
        submit(holds, [])
        time.sleep(0.2)
        start = time.monotonic()
        holds.s.close()
        assert select.select([busy], [], [], 60)[0], 'the GPU work never ended'
        read_for = time.monotonic() - start
        os.close(busy)
        finish(other, submit(other, tiny))
        assert server.poll() is None, 'gpud-host died'
        print('ok   a buffer that a context that ends had the last hold on stays until others have read it: %.0f ms' % (read_for * 1e3))

        if total < 1 or read_for < 0.2:
            print('SKIP: the GPU was busy for %.2f and %.2f s only' % (total, read_for))
            return 77
        passed = slowest < total / 4
        print('%s nobody waits for a context that ends: slowest submit %.0f ms, the GPU was busy for %.0f ms' %
              ('ok  ' if passed else 'FAIL', slowest * 1e3, total * 1e3))
    finally:
        server.terminate()
        try:
            server.wait(10)
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait()
        if not passed:
            log.seek(0)
            print(log.read()[-2000:], file=sys.stderr)
        shutil.rmtree(tmp)
    return 0 if passed else 1


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    sys.exit(main())
