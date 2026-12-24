#!/usr/bin/env python3
"""COPY_TRANSFER3D on a real gpud/vrend (patch 0200) and a failed command inside a stream (patch 0202).

usage: vtest-copy-transfer.py path/to/gpud-host

A texture whose storage lives on the host has no guest pages; a copy transfer moves its bytes through the guest pages of a transfer buffer.
- write to the host: the buffer's pages -> the texture;
- read back: the texture -> the buffer's pages, which vrend refused before 0200 because it demanded pages on the texture;
- a command that names a missing resource, in the middle of a stream: skipped, the commands after it run, the stream reports success and
  the context keeps working (before 0202 the stream failed and every later stream of the context was refused).
Host software GL is only the test stand-in.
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
SUBMIT_CMD, CREATE, ATTACH, PUSH, PULL, GET_STATUS = 6, 0x102, 0x104, 0x106, 0x107, 0x109
CCMD_COPY_TRANSFER3D = 45
W = H = 16
BYTES = W * H * 4
failures = []


def check(name, ok, detail=''):
    print(('ok   ' if ok else 'FAIL ') + name + (' ' + str(detail) if detail else ''), flush=True)
    if not ok:
        failures.append(name)


def status(conn, cmd, words):
    conn.send(cmd, words)
    return conn.recv(cmd, 1)[0]


def submit(conn, words):
    conn.send(SUBMIT_CMD, words)
    conn.send(GET_STATUS)
    return conn.recv(GET_STATUS, 1)[0]


def copy(texture, buffer, read_back):
    """VIRGL_CCMD_COPY_TRANSFER3D: texture, level, usage, stride, layer stride, box, the transfer buffer, its offset, flags
    (SYNCHRONIZED | READ_FROM_HOST for a read-back)."""
    return [CCMD_COPY_TRANSFER3D | 14 << 16, texture, 0, 0, W * 4, 0, 0, 0, 0, W, H, 1, buffer, 0, 3 if read_back else 0]


def words(data):
    return list(struct.unpack('=%dI' % (len(data) // 4), data))


def pull(conn, rid):
    conn.send(PULL, [rid, 0, 0, BYTES])
    reply = conn.recv(PULL, 1 + BYTES // 4)
    return reply[0], struct.pack('=%dI' % (BYTES // 4), *reply[1:])


def main():
    exe = Path(sys.argv[1]).resolve()
    tmp = Path(tempfile.mkdtemp(prefix='vtest-copy-transfer-', dir=os.environ.get('TMPDIR', '.')))
    env = dict(os.environ)
    env['PS5WL_GPUD_TEST_VIRGL'] = '1'
    env.setdefault('EGL_PLATFORM', 'surfaceless')
    env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
    server = subprocess.Popen([str(exe), str(tmp / 'vtest'), str(tmp / 'render')], env=env, stderr=subprocess.PIPE, text=True)
    try:
        for _ in range(100):
            if (tmp / 'vtest').exists():
                break
            if server.poll() is not None:
                raise RuntimeError('gpud-host exited: ' + server.stderr.read())
            time.sleep(0.05)
        a = wire.Conn(tmp / 'vtest', 'copy-transfer', capset=2)
        texture, buffer = 201, 202
        # PIPE_TEXTURE_2D, B8G8R8A8_UNORM, SAMPLER_VIEW | RENDER_TARGET: no backing, its storage is the host's
        check('texture created without guest pages', status(a, CREATE, [texture, 2, 1, (1 << 3) | (1 << 1), W, H, 1, 1, 0, 0, 0]) == 0)
        # PIPE_BUFFER of R8_UNORM with a private backing: the transfer buffer's guest pages
        check('transfer buffer created', status(a, CREATE, [buffer, 0, 64, 16, BYTES, 1, 1, 1, 0, 0, 0]) == 0)
        check('transfer buffer backing attached', status(a, ATTACH, [buffer, BYTES, 0]) == 0)
        first = bytes((i * 7 + 3) & 0xff for i in range(BYTES))
        check('buffer filled', status(a, PUSH, [buffer, 0, 0, BYTES] + words(first)) == 0)
        check('copy to the host (buffer -> texture)', submit(a, copy(texture, buffer, False)) == 0)
        check('buffer cleared', status(a, PUSH, [buffer, 0, 0, BYTES] + words(bytes(BYTES))) == 0)
        check('read-back (texture without pages -> buffer) accepted', submit(a, copy(texture, buffer, True)) == 0)
        rc, back = pull(a, buffer)
        check('read-back brought the texture bytes', rc == 0 and back == first)

        second = bytes((i * 13 + 1) & 0xff for i in range(BYTES))
        check('buffer filled again', status(a, PUSH, [buffer, 0, 0, BYTES] + words(second)) == 0)
        missing = copy(999, buffer, False)   # names a texture that does not exist
        stream_rc = submit(a, missing + copy(texture, buffer, False))
        check('a stream with a failed command in the middle reports success', stream_rc == 0, stream_rc)
        check('buffer cleared again', status(a, PUSH, [buffer, 0, 0, BYTES] + words(bytes(BYTES))) == 0)
        check('the next stream runs', submit(a, copy(texture, buffer, True)) == 0)
        rc, back = pull(a, buffer)
        check('the command after the failed one ran', rc == 0 and back == second)
    finally:
        server.terminate()
        try:
            server.wait(10)
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait()
        for p in tmp.iterdir():
            p.unlink()
        tmp.rmdir()
    if failures:
        print('FAILED:', ' '.join(failures))
        return 1
    print('vtest-copy-transfer: PASS')
    return 0


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    sys.exit(main())
