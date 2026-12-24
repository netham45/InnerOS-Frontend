#!/usr/bin/env python3
"""Check the listener of gpud.

usage: vtest-accept.py build/gpud/host-virgl/gpud-host
accept() failing for want of descriptors ends neither the listener (the queued connection is served once there are some) nor the retirement of OpenGL fences.
"""
import importlib.util
import os
from pathlib import Path
import resource
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('vtest_import', Path(__file__).with_name('vtest-import.py'))
wire = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wire)
SUBMIT2, SYNC_CREATE, SYNC_WAIT = 24, 19, 23


def fence(conn, seconds):
    """One fenced submit: True when its sync point signals within `seconds`."""
    conn.send(SYNC_CREATE, [0, 0])
    sid, = conn.recv(SYNC_CREATE, 1)
    conn.send(SUBMIT2, [1, 1, 9, 1, 10, 1, 0, 0, 0, 0, sid, 1, 0])
    conn.send(SYNC_WAIT, [0, 10000, sid, 1, 0])
    conn.recv(SYNC_WAIT, 0)
    fd = conn.recv_fd()
    ready, _, _ = select.select([fd], [], [], seconds)
    os.close(fd)
    return bool(ready)


def run(exe):
    with tempfile.TemporaryDirectory(prefix='accept-', dir=Path(exe).resolve().parent) as scratch:
        path = Path(scratch)
        env = dict(os.environ, PS5WL_GPUD_TEST_VIRGL='1')
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        with open(path / 'gpud.err', 'w') as errlog:
            server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render')], env=env, stderr=errlog)
        clients = []
        try:
            for _ in range(100):
                if (path / 'vtest').exists():
                    break
                assert server.poll() is None, 'gpud exited before listening'
                time.sleep(0.05)
            else:
                raise RuntimeError('gpud did not listen within 5 seconds')
            gl = wire.Conn(path / 'vtest', 'accept-gl', capset=2)
            clients.append(gl)
            assert fence(gl, 10), 'no fence signals at all'

            # no descriptor left for accept()
            limit = resource.prlimit(server.pid, resource.RLIMIT_NOFILE)
            used = {int(n) for n in os.listdir('/proc/%d/fd' % server.pid)}
            free = 0
            while free in used:
                free += 1
            resource.prlimit(server.pid, resource.RLIMIT_NOFILE, (free, limit[1]))
            late = socket.socket(socket.AF_UNIX)
            late.settimeout(5)
            late.connect(str(path / 'vtest'))
            name = b'late\0'
            late.sendall(struct.pack('=II', len(name), wire.CREATE_RENDERER) + name)
            late.sendall(struct.pack('=III', 1, wire.PROTOCOL_VERSION, 4))
            readable, _, _ = select.select([late], [], [], 0.5)
            assert not readable, 'the connection was accepted: the descriptor limit did not apply'
            resource.prlimit(server.pid, resource.RLIMIT_NOFILE, limit)
            assert fence(gl, 5), 'fences stopped retiring after a failed accept'
            print('ok   fences retire after a descriptor shortage')
            try:
                reply = late.recv(12)
            except socket.timeout:
                raise AssertionError('the listener ended on a failed accept') from None
            assert struct.unpack('=III', reply) == (1, wire.PROTOCOL_VERSION, 4), reply
            late.close()
            print('ok   accept survives a descriptor shortage')
        finally:
            for c in clients:
                c.s.close()
            server.terminate()
            server.wait(timeout=10)


if __name__ == '__main__':
    run(sys.argv[1])
    print('PASS')
