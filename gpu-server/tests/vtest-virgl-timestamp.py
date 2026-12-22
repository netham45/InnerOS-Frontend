#!/usr/bin/env python3
"""A guest GL timestamp query is answered on the guest's clock.

usage: vtest-virgl-timestamp.py PATH_TO_gpud-host   (built with virgl_gl)

A virtio-gpu guest reads glGetInteger64v(GL_TIMESTAMP) from its own CLOCK_MONOTONIC and takes a glQueryCounter
result from the host GPU's clock: the two must be the same clock. The host here plays a guest whose clock is 1000 s
behind the GPU's (GPUD_HOST_TEST_GUEST_CLOCK_BEHIND_NS).
"""
import importlib.util
import os
from pathlib import Path
import select
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('vtest_import', Path(__file__).with_name('vtest-import.py'))
wire = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wire)

TRANSFER_GET, SYNC_CREATE, SYNC_WAIT, SUBMIT_CMD2, CREATE_GLOBAL, GET_STATUS = 4, 19, 23, 24, 0x102, 0x109
# virgl_protocol.h: CREATE_OBJECT, END_QUERY, GET_QUERY_RESULT, VIRGL_OBJECT_QUERY; VIRGL_QUERY_TIMESTAMP
CREATE_OBJECT, END_QUERY, GET_QUERY_RESULT, OBJECT_QUERY, QUERY_TIMESTAMP = 1, 20, 21, 9, 2
BIND_CUSTOM = 1 << 17
BEHIND_NS = 1000 * 10**9


def cmd(op, obj, length):
    return op | obj << 8 | length << 16


def run(exe):
    with tempfile.TemporaryDirectory(prefix='winevenus-timestamp-', dir=ROOT / 'build') as scratch:
        work = Path(scratch)
        env = dict(os.environ, PS5WL_GPUD_TEST_VIRGL='1', GPUD_HOST_TEST_GUEST_CLOCK_BEHIND_NS=str(BEHIND_NS))
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        log = (work / 'gpud.log').open('w')
        server = subprocess.Popen([str(exe), str(work / 'vtest'), str(work / 'render')], env=env, stdout=log, stderr=log)
        try:
            for _ in range(200):
                if (work / 'vtest').exists():
                    break
                if server.poll() is not None:
                    raise RuntimeError('gpud exited during startup')
                time.sleep(.05)
            c = wire.Conn(work / 'vtest', 'timestamp', capset=2)

            def status():
                c.send(GET_STATUS)
                return c.recv(GET_STATUS, 1)[0]

            res = 7001
            c.send(CREATE_GLOBAL, [res, 0, 64, BIND_CUSTOM, 16, 1, 1, 1, 0, 0, 0])
            assert c.recv(CREATE_GLOBAL, 1) == (0,), 'query buffer refused'
            words = [cmd(CREATE_OBJECT, OBJECT_QUERY, 4), 1, QUERY_TIMESTAMP, 0, res,
                     cmd(END_QUERY, 0, 1), 1, cmd(GET_QUERY_RESULT, 0, 2), 1, 1]
            c.send(SYNC_CREATE, [0, 0])
            sync, = c.recv(SYNC_CREATE, 1)
            before = time.monotonic_ns() - BEHIND_NS
            # one sync point: vrend publishes a waiting query before the fence that covers it signals
            c.send(SUBMIT_CMD2, [1, 1, 9, len(words), 9 + len(words), 1, 0, 0, 0] + words + [sync, 1, 0])
            c.send(SYNC_WAIT, [0, 5000, sync, 1, 0])
            c.recv(SYNC_WAIT, 0)
            fd = c.recv_fd()
            assert select.select([fd], [], [], 5)[0] and os.read(fd, 1) == b'\x01', 'the query fence never signalled'
            os.close(fd)
            assert status() == 0, 'query submit refused'
            c.send(TRANSFER_GET, [res, 0, 16, 16, 0, 0, 0, 16, 1, 1, 16])
            data = bytearray()
            while len(data) < 16:
                part = c.s.recv(16 - len(data))
                assert part, 'connection closed'
                data += part
            state, size, value = struct.unpack('<IIQ', data)
            assert state == 1 and size == 8, 'timestamp query not done: %r' % ((state, size, value),)
            after = time.monotonic_ns() - BEHIND_NS
            off_ms = (value - before) / 1e6
            print('timestamp result is %.3f ms after the guest clock at submit' % off_ms)
            # 1 s of slack each way: the two clocks are read at different moments, and drivers calibrate coarsely
            ok = before - 10**9 <= value <= after + 10**9
        finally:
            server.kill()
            server.wait()
            said = (work / 'gpud.log').read_text(errors='replace')
        for line in ('first guest query of virgl type 2 (timestamp), guest clock known', 'vrend: guest timestamp queries: host GPU clock is'):
            if line not in said:
                print('gpud log lacks: ' + line)
                ok = False
    print('VTEST_VIRGL_TIMESTAMP_RESULT ' + ('PASS' if ok else 'FAIL: the result is on the host clock, not the guest\'s'))
    return 0 if ok else 1


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    raise SystemExit(run(Path(sys.argv[1]).resolve()))
