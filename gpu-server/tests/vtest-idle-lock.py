#!/usr/bin/env python3
"""Keep the compositor-equivalent GPUD idle callback bounded under slow clients.

usage: vtest-idle-lock.py build/gpud/host-virgl/gpud-host
Host-only GPUD lock injection is compiled out of the PS5 build.
"""
import array
import importlib.util
import os
from pathlib import Path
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


def run(exe):
    with tempfile.TemporaryDirectory(prefix='winevenus-idle-lock-', dir=ROOT / 'build/gpud') as scratch:
        path = Path(scratch)
        env = dict(os.environ)
        env.update(PS5WL_GPUD_TEST_VIRGL='1', GPUD_HOST_IDLE_PROBE=str(path / 'probe'),
                   GPUD_HOST_TEST_ACCEPT_LOCK_HOLD_MS='3000',
                   GPUD_HOST_TEST_ACCEPT_LOCK_MARK=str(path / 'held'))
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render')],
                                  env=env, stderr=subprocess.PIPE, text=True)
        clients = []
        fds = []
        try:
            for _ in range(100):
                if (path / 'vtest').exists() and (path / 'probe').exists():
                    break
                if server.poll() is not None:
                    raise RuntimeError('gpud exited before listening: ' + server.stderr.read())
                time.sleep(0.05)
            else:
                raise RuntimeError('gpud did not listen within 5 seconds')
            owner = wire.Conn(path / 'vtest', 'test-owner', capset=4)
            clients.append(owner.s)
            resource, fd = owner.blob()
            fds.append(fd)
            probe = socket.socket(socket.AF_UNIX)
            probe.settimeout(2)
            probe.connect(str(path / 'probe'))
            clients.append(probe)

            def idle():
                t0 = time.monotonic()
                probe.sendmsg([b'x'], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array('i', [fd]))])
                result, = struct.unpack('=i', probe.recv(4))
                return result, time.monotonic() - t0

            slow = socket.socket(socket.AF_UNIX)
            slow.connect(str(path / 'vtest'))  # the second accept holds clients_lock for 3 s
            clients.append(slow)
            for _ in range(100):
                if (path / 'held').exists():
                    break
                time.sleep(0.01)
            else:
                raise AssertionError('host lock contention marker absent')
            result, elapsed = idle()
            assert result == -110 and elapsed < 1.6, (result, elapsed)
            print('ok   held admission lock returns ETIMEDOUT within %0.3fs, no >3s main-loop stall' % elapsed)
            time.sleep(2.1)  # let host-only lock injection finish before new connection
            importer = wire.Conn(path / 'vtest', 'absent-venus-exporter', capset=2)
            clients.append(importer.s)
            importer.send(wire.IMPORT, [resource, 4096, 0, 0])  # no SCM_RIGHTS byte follows
            result, elapsed = idle()
            assert result == 0 and elapsed < 0.5, (result, elapsed)
            print('ok   missing importer fd waits only on its own worker; idle callback %0.3fs' % elapsed)
            print('VTEST_IDLE_LOCK_RESULT PASS')
        finally:
            for client in clients:
                client.close()
            for fd in fds:
                os.close(fd)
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
