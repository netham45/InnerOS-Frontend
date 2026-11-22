#!/usr/bin/env python3
"""Exercise a game-sized persistent HOST3D blob through native gpud/vrend.

Build gpud-host with -Dvirgl_gl=true -Dc_args=-DPS5WL_GPUD_HOST3D=1.
Host software GL is a test stand-in; the PS5 guest must use hardware virgl.
"""
import importlib.util
import mmap
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('vtest_import', Path(__file__).with_name('vtest-import.py'))
wire = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wire)

BLOB_SIZE = 192 << 20
BLOB_MAX = 256 << 20
CREATE_PIPE_RESOURCE = 48 | (11 << 16)


def run(exe):
    with tempfile.TemporaryDirectory(prefix='winevenus-host3d-large-', dir=ROOT / 'build') as scratch:
        path = Path(scratch)
        env = dict(os.environ)
        env['PS5WL_GPUD_TEST_VIRGL'] = '1'
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render')],
                                  env=env, stderr=subprocess.PIPE, text=True)
        conn = None
        try:
            for _ in range(100):
                if (path / 'vtest').exists():
                    break
                if server.poll() is not None:
                    raise RuntimeError('gpud exited before listening: ' + server.stderr.read())
                time.sleep(0.05)
            else:
                raise RuntimeError('gpud did not listen within five seconds')
            conn = wire.Conn(path / 'vtest', 'host3d-game-sized', capset=2)
            # virgl_protocol.h: PIPE_RESOURCE_CREATE with a 192MiB PIPE_BUFFER,
            # R8_UNORM, VERTEX_BUFFER and PERSISTENT|COHERENT storage flags.
            conn.send(6, [CREATE_PIPE_RESOURCE, 0, 64, 16, BLOB_SIZE,
                          1, 1, 1, 0, 0, 6, 0])
            conn.send(0x109)
            status, = conn.recv(0x109, 1)
            assert status == 0, ('pending GL resource creation', status)

            resource_id = 123
            conn.send(wire.CREATE_BLOB, [wire.BLOB_HOST3D, 1, BLOB_SIZE, 0,
                                         0, 0, resource_id])
            result, = conn.recv(wire.CREATE_BLOB, 1)
            assert result == resource_id, ('192MiB HOST3D create', result)
            fd = conn.recv_fd()
            try:
                assert os.fstat(fd).st_size == BLOB_SIZE, 'exported guest SHM length'
                with mmap.mmap(fd, BLOB_SIZE) as guest:
                    guest[0:4] = b'GAME'
                    guest[-4:] = b'HOST'
                    assert guest[0:4] == b'GAME' and guest[-4:] == b'HOST'
            finally:
                os.close(fd)
            conn.send(wire.RES_UNREF, [resource_id])
            assert conn.alive(), 'context survives freeing game-sized blob'

            # The core's HOST3D maximum is 256MiB.  Reject larger requests
            # without allocating a GL buffer, and keep the context available.
            conn.send(wire.CREATE_BLOB, [wire.BLOB_HOST3D, 1,
                                         BLOB_MAX + 4096, 0, 0, 0, resource_id + 1])
            no_id, error = conn.recv(wire.CREATE_BLOB, 2)
            assert no_id == 0 and error == 12, ('oversize status', no_id, error)
            assert conn.alive(), 'oversize rejection is resource-scoped'
            print('VTEST_HOST3D_LARGE_RESULT PASS size=201326592 max=268435456')
        finally:
            if conn is not None:
                conn.s.close()
            server.terminate()
            try:
                server.wait(10)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
            if server.returncode not in (0, -15):
                print('gpud stderr:', server.stderr.read(), file=sys.stderr)


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit('usage: vtest-host3d-large.py path/to/gpud-host')
    run(Path(sys.argv[1]).resolve())
