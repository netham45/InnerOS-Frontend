#!/usr/bin/env python3
"""Exercise negotiated retirement with real vrend and the native RAMMAP fixture.

Usage: python3 gpu-server/tests/vtest-retirement-proof.py path/to/gpud-host-inplace
"""
import errno
import importlib.util
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time


def load(name):
    spec = importlib.util.spec_from_file_location(name, Path(__file__).with_name(name + '.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


ar = load('vtest-attach-runs')
dumb = load('vtest-dumb-scanout')
GET_PARAM, CAP, RETIRE, ATTACH = 15, 0x10A5, 0x110, 0x101
REF, BACKING, OWNER, CLOSE, DUMB = 1, 2, 3, 4, 5
DONE, PENDING, REFUSED = 0, 1, 2


def proof(c, kind, rid, nonce, expect=None):
    words = kind, rid, nonce, 0
    until = time.monotonic() + 2
    while True:
        c.send(RETIRE, words)
        status, *echo = c.recv(RETIRE, 5)
        assert tuple(echo) == words, (status, echo, words)
        if expect is None or status != PENDING or expect == PENDING:
            if expect is not None:
                assert status == expect, (words, status, expect)
            return status
        assert time.monotonic() < until, ('retirement deadline', words)
        time.sleep(0.004)


def create(c, rid):
    return ar.status(c, ar.CREATE, [rid, 0, 64, 1 << 17, 16, 1, 1, 1, 0, 0, 0])


def attach_runs(c, rid, runs):
    return ar.status(c, ar.ATTACH_RUNS, [rid, len(runs), 0, len(runs)] + ar.run_words(runs))


def run(exe, path):
    ram = path / 'guest-ram'
    with ram.open('wb') as f:
        f.truncate(ar.RAM)
    map_fail, unmap_fail = path / 'failmap', path / 'failunmap'
    env = dict(os.environ, PS5WL_GPUD_TEST_VIRGL='1',
               GPUD_HOST_FAILMAP_FILE=str(map_fail), GPUD_HOST_FAILUNMAP_FILE=str(unmap_fail),
               GPUD_HOST_ACQUIRE_PROBE=str(path / 'acquire'))
    env.setdefault('EGL_PLATFORM', 'surfaceless')
    env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
    log_path = path / 'gpud.log'
    with log_path.open('w') as log:
        process = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render'), str(ram)],
                                   env=env, stdout=log, stderr=log)
    conns = []
    try:
        for _ in range(300):
            assert process.poll() is None, 'gpud exited during startup'
            if 'gpud inplace ready' in log_path.read_text() and (path / 'acquire').exists():
                break
            time.sleep(0.02)
        else:
            raise AssertionError('gpud did not arm the RAMMAP fixture')

        def connect(name):
            c = ar.wire.Conn(path / 'vtest', name, capset=2)
            c.s.settimeout(2)
            conns.append(c)
            c.send(GET_PARAM, [CAP])
            assert c.recv(GET_PARAM, 2) == (1, 1)
            return c

        def maps():
            return ar.mappings_of(process.pid, 'guest-ram')

        owner, peer, other = (connect(n) for n in ('owner', 'peer', 'other'))
        base = maps()
        assert create(owner, 401) == 0 and attach_runs(owner, 401, [(0x300000, 0x4000)]) == 0
        assert ar.status(peer, ATTACH, [401]) == 0 and maps() == base + 1
        # This unfenced stream has no guest sync point to act as retirement
        # proof; a real native marker still covers the ordered stream.
        peer.send(24, [1, 1, 9, 1, 10, 0, 0, 0, 0, 0])
        assert ar.status(peer, ar.GET_STATUS, []) == 0
        proof(owner, OWNER, 401, 1, PENDING)
        assert create(owner, 402) == 0 and maps() == base + 1
        assert create(other, 401) == errno.EEXIST
        proof(peer, REF, 401, 1, DONE)
        proof(owner, OWNER, 401, 1, DONE)
        assert maps() == base and create(other, 401) == 0
        assert attach_runs(other, 401, [(0x300000, 0x4000)]) == 0
        proof(other, BACKING, 401, 11, DONE)
        assert maps() == base and attach_runs(other, 401, [(0x300000, 0x4000)]) == 0
        proof(other, BACKING, 401, 10, REFUSED)
        assert maps() == base + 1
        proof(other, CLOSE, 0, 12, DONE)
        proof(other, CLOSE, 0, 12, DONE)  # terminal result is idempotent
        assert maps() == base
        print('PASS ordered refs, same ID, stale nonce and native CLOSE', flush=True)

        assert create(owner, 404) == 0 and attach_runs(owner, 404, [(0x500000, 0x4000)]) == 0
        early = connect('early-eof')
        assert ar.status(early, ATTACH, [404]) == 0
        early.send(24, [1, 1, 9, 1, 10, 0, 0, 0, 0, 0])
        assert ar.status(early, ar.GET_STATUS, []) == 0
        early.s.close()
        proof(owner, OWNER, 404, 2, DONE)
        assert maps() == base
        print('PASS unfenced producer EOF before owner retirement', flush=True)

        # Use the compositor ticket API: even after the core's RELEASE, a
        # dumb BO is not retired until the ticket and its window are gone.
        owner.send(dumb.BEGIN, [64, 64, 256, 2, 1, 501])
        rc, lo, hi = owner.recv(dumb.BEGIN, 3)
        assert rc == 0
        owner.send(dumb.RUNS, [lo, hi, 0, 1] + dumb.run_words([(0x400000, 0x4000)]))
        image = dumb.recv_final(owner)
        assert image[2] == 0 and maps() == base + 1
        with socket.socket(socket.AF_UNIX) as acq:
            acq.settimeout(2)
            acq.connect(str(path / 'acquire'))
            acq.sendall(b'A' + struct.pack('=Q23I', lo | hi << 32, *image[6:]))
            rc, _, _, ticket = struct.unpack('=iQQI', acq.recv(24, socket.MSG_WAITALL))
            assert rc == 0
            assert ar.status(owner, dumb.RELEASE, [lo, hi]) == 0
            for _ in range(3):
                proof(owner, DUMB, 501, 3, PENDING)
                assert maps() == base + 1
                time.sleep(0.01)
            acq.sendall(b'R' + struct.pack('=I', ticket))
            assert struct.unpack('=i', acq.recv(4, socket.MSG_WAITALL)) == (0,)
            proof(owner, DUMB, 501, 3, DONE)
        assert maps() == base
        print('PASS dumb alias waits through compositor ticket and native unmap', flush=True)

        # MAP #1 successfully donates a window. MAP #2 and rollback UNMAP
        # both fail. The failure still has an attributable retirement token.
        assert create(owner, 403) == 0
        map_fail.write_text('1 1\n')
        unmap_fail.touch()
        runs = [(0x800000 + 0x8000 * i, 0x4000) for i in range(65)]
        assert attach_runs(owner, 403, runs) == 4095 and maps() == base + 64
        unmap_fail.unlink()
        proof(owner, BACKING, 403, 4, DONE)
        assert maps() == base
        assert attach_runs(owner, 403, [(0x900000, 0x4000)]) == 0
        unmap_fail.touch()
        proof(owner, OWNER, 403, 5, REFUSED)
        assert owner.alive() and maps() == base + 1
        assert create(peer, 403) == errno.EEXIST
        unmap_fail.unlink()
        proof(owner, OWNER, 403, 6, DONE)
        assert maps() == base
        print('PASS scoped rollback, failed native UNMAP, and exact retry', flush=True)

        assert create(owner, 405) == 0 and attach_runs(owner, 405, [(0xa00000, 0x4000)]) == 0
        second = connect('second-writer')
        for writer in (peer, second):
            assert ar.status(writer, ATTACH, [405]) == 0
            writer.send(24, [1, 1, 9, 1, 10, 0, 0, 0, 0, 0])
            assert ar.status(writer, ar.GET_STATUS, []) == 0
        proof(owner, BACKING, 405, 7, DONE)
        assert maps() == base and ar.status(second, ATTACH, [405]) == errno.EEXIST
        proof(peer, REF, 405, 2, DONE)
        proof(second, REF, 405, 1, DONE)
        proof(owner, OWNER, 405, 8, DONE)
        print('PASS backing retirement with two unfenced producers, ID retained through detach', flush=True)
    except Exception:
        print(log_path.read_text(), file=sys.stderr)
        raise
    finally:
        unmap_fail.unlink(missing_ok=True)
        for c in conns:
            c.s.close()
        process.terminate()
        try:
            process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    with tempfile.TemporaryDirectory(prefix='gpud-proof-') as path:
        run(Path(sys.argv[1]).resolve(), Path(path))
