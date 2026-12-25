#!/usr/bin/env python3
"""A real draw through gpud/vrend: shaders, their program linked by vrend's shader workers (patch 0177), a triangle strip over the render target, the
pixels read back (patch 0205).  The host GL is Zink over lavapipe with Mesa's GL threading on (mesa_glthread=true): the calls that set a program up (glAttachShader and the
like) then run on the submitting context's own GL thread, later, and a link on a worker that does not wait for them finds "no shaders attached"
(Xwayland's glamor shaders failed that way on every boot).  Several programs in a row, each drawn once: every draw must give its colour.

usage: vtest-gl-draw.py path/to/gpud-host
"""
import importlib.util
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time

spec = importlib.util.spec_from_file_location('vtest_import', Path(__file__).with_name('vtest-import.py'))
wire = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wire)
SUBMIT_CMD, CREATE, GET_STATUS, TRANSFER_GET = 6, 0x102, 0x109, 4
# virgl_protocol.h
CREATE_OBJECT, BIND_OBJECT, SET_VIEWPORT, SET_FRAMEBUFFER, SET_VERTEX_BUFFERS, CLEAR, DRAW_VBO, INLINE_WRITE, BIND_SHADER = 1, 2, 4, 5, 6, 7, 8, 9, 31
OBJ_BLEND, OBJ_RASTERIZER, OBJ_DSA, OBJ_SHADER, OBJ_VERTEX_ELEMENTS, OBJ_SURFACE = 1, 2, 3, 4, 5, 8
FORMAT_B8G8R8A8, FORMAT_R8, FORMAT_R32G32B32A32_FLOAT = 1, 64, 31
W = H = 16
PROGRAMS = 6
failures = []


def check(name, ok, detail=''):
    print(('ok   ' if ok else 'FAIL ') + name + (' ' + str(detail) if detail else ''), flush=True)
    if not ok:
        failures.append(name)


def cmd(op, obj, body):
    return [op | obj << 8 | len(body) << 16] + body


def f(x):
    return struct.unpack('=I', struct.pack('=f', x))[0]


def text_words(text):
    raw = text.encode() + b'\0'
    raw += b'\0' * (-len(raw) % 4)
    return list(struct.unpack('=%dI' % (len(raw) // 4), raw)), len(text) + 1


def shader(handle, kind, text):
    words, length = text_words(text)
    return cmd(CREATE_OBJECT, OBJ_SHADER, [handle, kind, length, 300, 0] + words)


VS = 'VERT\nDCL IN[0]\nDCL OUT[0], POSITION\n  0: MOV OUT[0], IN[0]\n  1: END\n'


def fs(rgba):
    return ('FRAG\nPROPERTY FS_COLOR0_WRITES_ALL_CBUFS 1\nDCL OUT[0], COLOR\nIMM[0] FLT32 {%f, %f, %f, %f}\n'
            '  0: MOV OUT[0], IMM[0]\n  1: END\n' % rgba)


def status(conn, op, words):
    conn.send(op, words)
    return conn.recv(op, 1)[0]


def submit(conn, words):
    conn.send(SUBMIT_CMD, words)
    conn.send(GET_STATUS)
    return conn.recv(GET_STATUS, 1)[0]


def read_pixel(conn, rt):
    conn.send(TRANSFER_GET, [rt, 0, 0, 0, 0, 0, 0, W, H, 1, W * H * 4])
    data = b''   # a TRANSFER_GET reply is the bytes alone
    while len(data) < W * H * 4:
        part = conn.s.recv(W * H * 4 - len(data))
        if not part:
            raise RuntimeError('vtest EOF')
        data += part
    return data[(H // 2 * W + W // 2) * 4:(H // 2 * W + W // 2) * 4 + 4]


def draw_programs(a, programs):
    """Draws once with each of `programs` programs on the connection a and checks the pixels."""
    rt, vb = 301, 302
    check('render target created', status(a, CREATE, [rt, 2, FORMAT_B8G8R8A8, (1 << 1) | (1 << 3), W, H, 1, 1, 0, 0, 0]) == 0)
    check('vertex buffer created', status(a, CREATE, [vb, 0, FORMAT_R8, 1 << 4, 64, 1, 1, 1, 0, 0, 0]) == 0)
    quad = [f(v) for v in (-1, -1, 0, 1, 1, -1, 0, 1, -1, 1, 0, 1, 1, 1, 0, 1)]
    setup = (cmd(CREATE_OBJECT, OBJ_SURFACE, [1, rt, FORMAT_B8G8R8A8, 0, 0]) +
             cmd(CREATE_OBJECT, OBJ_BLEND, [2, 0, 0, 0xf << 27] + [0] * 7) +
             cmd(CREATE_OBJECT, OBJ_DSA, [3, 0, 0, 0, 0]) +
             cmd(CREATE_OBJECT, OBJ_RASTERIZER, [4, (1 << 1) | (1 << 29), f(1.0), 0, 0, f(1.0), 0, 0, 0]) +
             cmd(CREATE_OBJECT, OBJ_VERTEX_ELEMENTS, [5, 0, 0, 0, FORMAT_R32G32B32A32_FLOAT]) +
             cmd(BIND_OBJECT, OBJ_BLEND, [2]) + cmd(BIND_OBJECT, OBJ_DSA, [3]) +
             cmd(BIND_OBJECT, OBJ_RASTERIZER, [4]) + cmd(BIND_OBJECT, OBJ_VERTEX_ELEMENTS, [5]) +
             cmd(SET_FRAMEBUFFER, 0, [1, 0, 1]) +
             cmd(SET_VIEWPORT, 0, [0, f(W / 2), f(H / 2), f(0.5), f(W / 2), f(H / 2), f(0.5)]) +
             cmd(INLINE_WRITE, 0, [vb, 0, 0, 0, 0, 0, 0, 0, 64, 1, 1] + quad) +
             cmd(SET_VERTEX_BUFFERS, 0, [16, 0, vb]) +
             shader(6, 0, VS) + cmd(BIND_SHADER, 0, [6, 0]))
    check('state set up', submit(a, setup) == 0)
    for i in range(programs):
        rgba = ((i % 3 == 0) * 1.0, (i % 3 == 1) * 1.0, (i % 3 == 2) * 1.0, 1.0)
        draw = (cmd(CLEAR, 0, [4, f(0.5), f(0.5), f(0.5), f(1.0), 0, 0, 0]) +
                shader(10 + i, 1, fs(rgba)) + cmd(BIND_SHADER, 0, [10 + i, 1]) +
                cmd(DRAW_VBO, 0, [0, 4, 5, 0, 1, 0, 0, 0, 0, 0, 3, 0]))
        rc = submit(a, draw)
        pixel = read_pixel(a, rt)
        want = bytes((int(rgba[2] * 255), int(rgba[1] * 255), int(rgba[0] * 255), 255))   # B, G, R, A
        check('program %d draws its colour' % i, rc == 0 and pixel == want, (rc, pixel.hex(), want.hex()))


def main():
    exe = Path(sys.argv[1]).resolve()
    tmp = Path(tempfile.mkdtemp(prefix='vtest-gl-draw-', dir=os.environ.get('TMPDIR', '.')))
    env = dict(os.environ)
    env['PS5WL_GPUD_TEST_VIRGL'] = '1'
    env['mesa_glthread'] = 'true'
    env['GALLIUM_DRIVER'] = 'zink'            # the host GL of the console and the test bed (Zink), here over lavapipe
    env['LIBGL_ALWAYS_SOFTWARE'] = '1'        # Zink takes a CPU Vulkan device only then
    env.setdefault('EGL_PLATFORM', 'surfaceless')
    env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
    server = subprocess.Popen([str(exe), str(tmp / 'vtest'), str(tmp / 'render')], env=env, stderr=subprocess.PIPE, text=True)
    ended = False
    try:
        for _ in range(100):
            if (tmp / 'vtest').exists():
                break
            if server.poll() is not None:
                raise RuntimeError('gpud-host exited: ' + server.stderr.read())
            time.sleep(0.05)
        a = wire.Conn(tmp / 'vtest', 'gl-draw', capset=2)
        draw_programs(a, PROGRAMS)
        ended = True
    finally:
        server.terminate()
        try:
            _, err = server.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            server.kill()
            _, err = server.communicate()
        if failures or not ended:
            print('\n'.join(line for line in err.splitlines() if not line.startswith('gpud venus'))[-6000:], file=sys.stderr)
        for p in tmp.iterdir():
            p.unlink()
        tmp.rmdir()
    if failures:
        print('FAILED:', ' '.join(failures))
        return 1
    print('vtest-gl-draw: PASS')
    return 0


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    sys.exit(main())
