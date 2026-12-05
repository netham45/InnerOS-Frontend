#!/usr/bin/env python3
"""Check that an in-flight RAMMAP UNMAP cannot certify or recycle its ID.

Run against gpud-host-inplace. A pipe gates a real provider UNMAP after the
renderer revoked its iov. Only the resource under retirement stays pending.
"""
import errno
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('attach_runs', Path(__file__).with_name('vtest-attach-runs.py'))
ar = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ar)
ATTACH_GLOBAL, RESOURCE_RETIRE = 0x101, 0x110
PARAM_RETIRE_PROOF = 0x10A5
OWNER, DONE, PENDING = 3, 0, 1


def enable_retirement(conn):
    conn.send(ar.GET_PARAM, [PARAM_RETIRE_PROOF])
    if conn.recv(ar.GET_PARAM, 2) != (1, 1):
        raise RuntimeError('retirement proof not negotiated')


def retire(conn, ident, nonce):
    req = (OWNER, ident, nonce, 0)
    conn.send(RESOURCE_RETIRE, req)
    result, *echo = conn.recv(RESOURCE_RETIRE, 5)
    if tuple(echo) != req:
        raise RuntimeError(f'wrong retirement generation: {echo!r}, expected {req!r}')
    return result


def wait_marker(log, server, marker):
    deadline = time.monotonic() + 6
    while marker not in log.read_text(errors='replace'):
        if server.poll() is not None or time.monotonic() >= deadline:
            raise RuntimeError(f'gpud did not reach {marker!r}')
        time.sleep(.01)


def main(exe):
    with tempfile.TemporaryDirectory(prefix='virgl-retire-proof-', dir=ROOT / 'build/gpud') as scratch:
        path = Path(scratch)
        guest = path / 'guest-ram'
        with guest.open('wb') as f:
            f.truncate(ar.RAM)
        log = path / 'gpud.log'
        gate_r, gate_w = os.pipe()
        env = dict(os.environ, PS5WL_GPUD_TEST_VIRGL='1', GPUD_HOST_TEST_VIRGL_UNMAP_GATE=str(gate_r))
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        conns = []
        with log.open('w') as out:
            server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render'), str(guest)],
                                      env=env, pass_fds=(gate_r,), stderr=out)
            os.close(gate_r)
            try:
                wait_marker(log, server, 'gpud inplace ready')
                a = ar.wire.Conn(path / 'vtest', 'retiring-rammap', capset=2)
                conns.append(a)
                b = ar.wire.Conn(path / 'vtest', 'unrelated-rammap', capset=2)
                conns.append(b)
                enable_retirement(a)
                enable_retirement(b)
                ident = 305
                args = [ident, 0, 64, 16, 4096, 1, 1, 1, 0, 0, 0]
                baseline = ar.mappings_of(server.pid, str(guest))
                if ar.status(a, ar.CREATE, args):
                    raise RuntimeError('could not create the resource to retire')
                if ar.status(a, ar.ATTACH_RUNS, [ident, 1, 0, 1] + ar.run_words([(0x400000, 4096)])):
                    raise RuntimeError('could not attach a real RAMMAP window')
                if ar.mappings_of(server.pid, str(guest)) != baseline + 1:
                    raise RuntimeError('the resource has no real alias to retire')
                nonce = 1
                if retire(a, ident, nonce) != PENDING:
                    raise RuntimeError('first retirement query did not report PENDING')
                wait_marker(log, server, 'synthetic VirGL RAMMAP UNMAP held')
                if retire(a, ident, nonce) != PENDING:
                    raise RuntimeError('held UNMAP unexpectedly certified retirement')
                if ar.mappings_of(server.pid, str(guest)) != baseline + 1:
                    raise RuntimeError('held UNMAP prematurely released guest RAM')
                if ar.status(b, ar.CREATE, args) != errno.EEXIST:
                    raise RuntimeError('retiring ID could be reused before backing proof')
                if ar.status(b, ATTACH_GLOBAL, [ident]) != errno.EBUSY:
                    raise RuntimeError('the retiring generation accepted a new attachment')
                if ar.status(b, ar.CREATE, [ident + 1] + args[1:]):
                    raise RuntimeError('held UNMAP blocked an unrelated CREATE')
                deadline = time.monotonic() + 1
                while True:
                    result = retire(b, ident + 1, nonce)
                    if result == DONE:
                        break
                    if result != PENDING or time.monotonic() >= deadline:
                        raise RuntimeError(f'unrelated retirement could not pass held UNMAP: {result}')
                    time.sleep(.01)
                os.write(gate_w, b'\x01')
                deadline = time.monotonic() + 6
                while True:
                    result = retire(a, ident, nonce)
                    if result == DONE:
                        break
                    if result != PENDING or time.monotonic() >= deadline:
                        raise RuntimeError(f'UNMAP did not produce a retirement proof: {result}')
                    time.sleep(.01)
                if ar.mappings_of(server.pid, str(guest)) != baseline:
                    raise RuntimeError('positive proof while a RAMMAP alias still exists')
                if ar.status(b, ar.CREATE, args):
                    raise RuntimeError('the retired ID is still reserved after proof')
                print('PASS unrelated CREATE and retirement bypassed UNMAP; proven release allowed same-ID reuse')
            except BaseException:
                print(log.read_text(errors='replace')[-8000:], file=sys.stderr)
                raise
            finally:
                os.close(gate_w)
                for conn in conns:
                    conn.s.close()
                server.terminate()
                try:
                    server.wait(6)
                except subprocess.TimeoutExpired:
                    server.kill()
                    server.wait()


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit(f'usage: {sys.argv[0]} path/to/gpud-host-inplace')
    main(Path(sys.argv[1]).resolve())
