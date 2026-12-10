#!/usr/bin/env python3
"""Real vrend decode error must not close a healthy virgl peer's socket.

usage: vtest-submit-status.py build/gpud/host-virgl/gpud-host
Host software GL is only the native fixture renderer, never guest acceptance.
"""
import errno
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import struct

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('vtest_import', Path(__file__).with_name('vtest-import.py'))
wire = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wire)
SUBMIT2, GET_PARAM, GET_STATUS = 24, 15, 0x109
PARAM_SUBMIT_STATUS = 0x10A2
PARAM_TRANSFER_STATUS = 0x10A6
TRANSFER_GET, TRANSFER_PUT = 4, 5


def run(exe):
    with tempfile.TemporaryDirectory(prefix='winevenus-submit-', dir=ROOT / 'build/gpud') as scratch:
        path = Path(scratch)
        env = dict(os.environ)
        env['PS5WL_GPUD_TEST_VIRGL'] = '1'
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render')],
                                  env=env, stderr=subprocess.PIPE, text=True)
        clients = []
        try:
            for _ in range(100):
                if (path / 'vtest').exists():
                    break
                if server.poll() is not None:
                    raise RuntimeError('gpud exited before listening: ' + server.stderr.read())
                time.sleep(0.05)
            else:
                raise RuntimeError('gpud did not listen within 5 seconds')
            a = wire.Conn(path / 'vtest', 'bad-sampler-view', capset=2)
            b = wire.Conn(path / 'vtest', 'healthy-peer', capset=2)
            clients.extend((a, b))

            def check(name, condition):
                if not condition:
                    raise AssertionError(name)
                print('ok  ', name, flush=True)

            def submit(conn, words):
                # One flagged ring-0 SUBMIT2 batch; b[1]=9 points at the
                # pinned vrend command stream, with no output-sync points.
                conn.send(SUBMIT2, [1, 1, 9, len(words), 9 + len(words), 0, 0, 0, 0] + words)

            def status(conn):
                conn.send(GET_STATUS)
                result, = conn.recv(GET_STATUS, 1)
                return result
            for conn in (a, b):
                conn.send(GET_PARAM, [PARAM_SUBMIT_STATUS])
                check('ordered per-client submit status advertised', conn.recv(GET_PARAM, 2) == (1, 1))
                conn.send(GET_PARAM, [PARAM_SUBMIT_STATUS + 1])
                check('unknown parameter remains unsupported', conn.recv(GET_PARAM, 2) == (0, 0))

            check('initial status zero', status(a) == 0)
            # virgl_protocol.h: CREATE_OBJECT/SAMPLER_VIEW, handle 37 absent.
            # The same malformed operand failed on the FreeBSD renderer.
            submit(a, [0x00060601, 100, 37, 0x02000002, 0, 0, 0])
            check('decoder error belongs to failing client', status(b) == 0)
            rejected = status(a)
            check('real vrend rejects missing-handle sampler view with positive errno (%d)' % rejected,
                  0 < rejected < 4096)
            check('decoder error returned exactly once', status(a) == 0)
            # Opt-in transfers return a status before readback bytes; a bad
            # resource is a command error, never a reason to drop the socket.
            a.send(GET_PARAM, [PARAM_TRANSFER_STATUS])
            check('framed transfer status advertised', a.recv(GET_PARAM, 2) == (1, 1))
            missing = [0xdeadbeef, 0, 0, 0, 0, 0, 0, 1, 1, 1, 4]
            a.send(TRANSFER_GET, missing)
            check('unknown GET reports EINVAL without pretending pixel bytes',
                  struct.unpack('=I', a.s.recv(4))[0] == errno.EINVAL)
            a.send(TRANSFER_PUT, missing + [0])
            check('unknown PUT reports EINVAL', struct.unpack('=I', a.s.recv(4))[0] == errno.EINVAL)
            check('both failed transfers preserve the VirGL context and peer',
                  a.alive() and b.alive())
            check('invalid decode leaves other context alive', a.alive() and b.alive())
            # vrend_report_buffer_error marks the failing context in_error;
            # a subsequent legal NOP on it fails until the guest recreates
            # that context. This is not a transport failure.
            submit(a, [0])
            check('poisoned renderer context reports failure, not false success', status(a) != 0)
            # A rejected batch must not strand its waiter: a fenced SUBMIT2 that the decoder rejects signals its sync point
            # (the context is dead after the decode error; the guest's fence for it would otherwise never complete and the app hangs forever).
            SYNC_CREATE, SYNC_WAIT = 19, 23
            a.send(SYNC_CREATE, [0, 0])
            sync_id, = a.recv(SYNC_CREATE, 1)
            words = [0]      # a legal NOP: rejected only because the context is dead
            a.send(SUBMIT2, [1, 1, 9, len(words), 9 + len(words), 1, 0, 0, 0] + words + [sync_id, 1, 0])
            a.send(SYNC_WAIT, [0, 0xffffffff, sync_id, 1, 0])   # no timeout: only the sync point wakes it
            a.recv(SYNC_WAIT, 0)
            fd = a.recv_fd()
            import select
            ready = select.select([fd], [], [], 3)[0]
            os.close(fd)
            check('a rejected fenced submit still signals its sync point (no hang)', bool(ready))
            # A fence-only (no decoder words) SUBMIT2 still starts a new
            # per-client status; it cannot replay a prior decode failure.
            submit(a, [])
            check('zero-word submit resets only that client status', status(a) == 0)
            # A distinct running guest context must continue normally.
            submit(b, [0])
            check('healthy peer still submits to real vrend', status(b) == 0)
            check('no phantom decoder error on healthy peer', status(b) == 0 and a.alive() and b.alive())
            malformed = wire.Conn(path / 'vtest', 'malformed-status', capset=2)
            clients.append(malformed)
            malformed.send(GET_STATUS, [0])
            check('malformed status query returns EPROTO and preserves all peers',
                  malformed.recv(GET_STATUS, 1) == (errno.EPROTO,) and
                  malformed.alive() and a.alive() and b.alive())
            unknown = wire.Conn(path / 'vtest', 'unknown-command', capset=2)
            clients.append(unknown)
            unknown.send(GET_STATUS + 1)
            check('unrelated unknown command still disconnects only its sender',
                  not unknown.alive() and a.alive() and b.alive())
            print('VTEST_SUBMIT_STATUS_RESULT PASS')
        finally:
            for conn in clients:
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
