#!/usr/bin/env python3
"""Exercise the private virgl staging release wire on a real native gpud/vrend.

usage: vtest-staging-release.py build/gpud/host-virgl/gpud-host
The host software renderer is a test stand-in; guest software GL is not accepted.
"""
import errno
import importlib.util
import os
from pathlib import Path
import struct
import resource
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('vtest_import', Path(__file__).with_name('vtest-import.py'))
wire = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wire)
CREATE, ATTACH, DETACH, PUSH, PULL, RELEASE = 0x102, 0x104, 0x105, 0x106, 0x107, 0x108
PAGE = os.sysconf('SC_PAGESIZE')


def status(conn, cmd, words):
    conn.send(cmd, words)
    return conn.recv(cmd, 1)[0]


def run(exe):
    with tempfile.TemporaryDirectory(prefix='winevenus-staging-', dir=ROOT / 'build/gpud') as scratch:
        path = Path(scratch)
        env = dict(os.environ)
        env['PS5WL_GPUD_TEST_VIRGL'] = '1'
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render')],
                                  env=env, stderr=subprocess.PIPE, text=True)
        connections = []
        try:
            for _ in range(100):
                if (path / 'vtest').exists():
                    break
                if server.poll() is not None:
                    raise RuntimeError('gpud exited before listening: ' + server.stderr.read())
                time.sleep(0.05)
            else:
                raise RuntimeError('gpud did not listen within 5 seconds')
            a = wire.Conn(path / 'vtest', 'staging-owner', capset=2)
            b = wire.Conn(path / 'vtest', 'staging-foreign', capset=2)
            connections.extend((a, b))

            def check(name, condition):
                if not condition:
                    raise AssertionError(name)
                print('ok  ', name, flush=True)

            rid, size = 101, PAGE * 4
            # virgl_hw.h: PIPE_BUFFER=0, VIRGL_FORMAT_R8_UNORM=64,
            # VIRGL_BIND_VERTEX_BUFFER=(1<<4).
            create_rc = status(a, CREATE, [rid, 0, 64, 16, size, 1, 1, 1, 0, 0, 0])
            check('real virgl buffer created rc=%d' % create_rc, create_rc == 0)
            check('private backing mmap and iov attached', status(a, ATTACH, [rid, size, 0]) == 0)
            check('other context cannot release owned staging',
                  status(b, RELEASE, [rid, 0, 0, size]) == wire.ENOENT)
            check('zero release fails without disconnect',
                  status(a, RELEASE, [rid, 0, 0, 0]) == wire.EINVAL)
            check('out-of-range release fails without disconnect',
                  status(a, RELEASE, [rid, 1, 0, size]) == wire.EINVAL)
            check('unknown private backing fails without disconnect',
                  status(a, RELEASE, [rid + 1, 0, 0, PAGE]) == wire.ENOENT)
            check('resource >1GiB rejected without allocation',
                  status(a, ATTACH, [rid, 1, 1]) == wire.EINVAL)
            fill = b'X' * size
            check('PUSH stages four pages',
                  status(a, PUSH, [rid, 0, 0, size] + list(struct.unpack('=%dI' % (size // 4), fill))) == 0)
            check('partial boundary pages and two full interior pages release',
                  status(a, RELEASE, [rid, 101, 0, size - 202]) == 0)
            for offset in (0, size - 100):
                a.send(PULL, [rid, offset, 0, 100])
                response = a.recv(PULL, 26)
                check('partial page bytes retained and PULL returns exact snapshot',
                      response[0] == 0 and struct.pack('=25I', *response[1:]) == b'X' * 100)
            a.send(PULL, [rid, 0, 0, 0])
            check('zero-byte PULL accepted', a.recv(PULL, 1) == (0,))
            check('both contexts stay responsive', a.alive() and b.alive())
            check('detaching private backing succeeds', status(a, DETACH, [rid]) == 0)
            check('detached backing cannot be released',
                  status(a, RELEASE, [rid, 0, 0, PAGE]) == wire.ENOENT)
            a.send(wire.RES_UNREF, [rid])
            check('connections healthy after last unref', a.alive() and b.alive())
            # Restrict only the already-initialized host fixture's virtual
            # address space. A real mmap ENOMEM must return one resource
            # status, not tear down either renderer context or socket.
            failed_id = rid + 1
            check('second virgl resource created',
                  status(a, CREATE, [failed_id, 0, 64, 16, PAGE, 1, 1, 1, 0, 0, 0]) == 0)
            vm_pages = int((Path('/proc') / str(server.pid) / 'statm').read_text().split()[0])
            old_soft, old_hard = resource.prlimit(server.pid, resource.RLIMIT_AS)
            resource.prlimit(server.pid, resource.RLIMIT_AS,
                            (vm_pages * PAGE + 64 * 1024 * 1024, old_hard))
            try:
                check('real backing mmap ENOMEM is resource-scoped',
                      status(a, ATTACH, [failed_id, 256 * 1024 * 1024, 0]) == errno.ENOMEM)
                check('failed attach leaves both contexts responsive', a.alive() and b.alive())
                check('peer can still attach an independent backing',
                      status(b, CREATE, [failed_id + 1, 0, 64, 16, PAGE, 1, 1, 1, 0, 0, 0]) == 0 and
                      status(b, ATTACH, [failed_id + 1, PAGE, 0]) == 0)
                check('peer detach still succeeds', status(b, DETACH, [failed_id + 1]) == 0)
                b.send(wire.RES_UNREF, [failed_id + 1])
                check('backing rejection did not quarantine renderer', a.alive() and b.alive())
            finally:
                resource.prlimit(server.pid, resource.RLIMIT_AS, (old_soft, old_hard))
            check('failed resource remains attachable after memory recovers',
                  status(a, ATTACH, [failed_id, PAGE, 0]) == 0)
            check('recovered backing detached exactly once',
                  status(a, DETACH, [failed_id]) == 0 and
                  status(a, DETACH, [failed_id]) == errno.EINVAL)
            a.send(wire.RES_UNREF, [failed_id])
            check('contexts remain live after recovered resource unref', a.alive() and b.alive())
            print('VTEST_STAGING_RELEASE_RESULT PASS')
        finally:
            for conn in connections:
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
        raise SystemExit(__doc__)
    run(Path(sys.argv[1]).resolve())
