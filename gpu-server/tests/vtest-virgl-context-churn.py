#!/usr/bin/env python3
"""Reproduce per-client vrend/EGL teardown growth without a guest.

Run on the Linux VM/host with its native Mesa EGL+Zink, not as a guest-rendering
acceptance path: vtest-virgl-context-churn.py gpud-host [N=1000]. The GPUD
binary must include the test-only 100-destroy census in vtest.c. A real
glmark2 desktop gate separately tests scanout/readback and main-loop latency.
"""
import os
from pathlib import Path
import re
import socket
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
CENSUS = re.compile(r'virgl context census created=(\d+) destroyed=(\d+) live=(\d+)')


def packet(sock, command, words=()):
    sock.sendall(struct.pack('=II', len(words), command) +
                 struct.pack(f'={len(words)}I', *words))


def receive(sock, nbytes):
    result = bytearray()
    while len(result) < nbytes:
        part = sock.recv(nbytes - len(result))
        if not part:
            raise RuntimeError('vtest peer closed during handshake')
        result += part
    return bytes(result)


def create_context(path, serial):
    client = socket.socket(socket.AF_UNIX)
    client.settimeout(10)
    client.connect(str(path))
    name = f'churn-{serial}\0'.encode()
    client.sendall(struct.pack('=II', len(name), 8) + name)
    packet(client, 11, [4])  # PROTOCOL_VERSION
    if struct.unpack('=III', receive(client, 12)) != (1, 11, 4):
        raise RuntimeError('bad vtest protocol version')
    packet(client, 17, [1])  # CONTEXT_INIT, virgl capset 1
    packet(client, 10)  # PING: orders this client's CONTEXT_INIT and detects refusal
    if struct.unpack('=II', receive(client, 8)) != (0, 10):
        raise RuntimeError('virgl context creation or ping failed')
    return client


def rss_kib(pid):
    values = {}
    for row in Path(f'/proc/{pid}/status').read_text().splitlines():
        if row.startswith(('VmRSS:', 'RssAnon:', 'RssFile:', 'RssShmem:')):
            key, value = row.split(':', 1)
            values[key] = int(value.strip().split()[0])
    return values


def census(log):
    matches = CENSUS.findall(log.read_text(errors='replace'))
    if not matches:
        return None
    return tuple(map(int, matches[-1]))


def main(executable, cycles):
    with tempfile.TemporaryDirectory(prefix='winevenus-ctx-churn-', dir=ROOT / 'build/gpud') as scratch:
        work = Path(scratch)
        logpath = work / 'gpud.log'
        env = dict(os.environ)
        env['PS5WL_GPUD_TEST_VIRGL'] = '1'
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        # Zink is the memory gate; llvmpipe is allowed only to prove worker
        # lock/unlock order when the remote Vulkan stand-in cannot initialize.
        env['GALLIUM_DRIVER'] = os.environ.get('PS5WL_GPUD_TEST_DRIVER', 'zink')
        env.setdefault('VK_LOADER_DEBUG', 'error,warn')
        env.setdefault('MESA_DEBUG', 'context')
        with logpath.open('w') as server_log:
            server = subprocess.Popen([str(executable), str(work / 'vtest'), str(work / 'render')],
                                      env=env, stdout=server_log, stderr=server_log)
            try:
                for _ in range(200):
                    if (work / 'vtest').exists():
                        break
                    if server.poll() is not None:
                        raise RuntimeError('gpud exited before vtest: ' + logpath.read_text(errors='replace')[-3000:])
                    time.sleep(0.05)
                else:
                    raise RuntimeError('gpud vtest socket did not appear')
                samples = [(0, rss_kib(server.pid))]
                print(f'cycles=0 rss={samples[0][1]}', flush=True)
                for i in range(1, cycles + 1):
                    create_context(work / 'vtest', i).close()
                    if i % 100:
                        continue
                    deadline = time.monotonic() + 20
                    while time.monotonic() < deadline:
                        if server.poll() is not None:
                            raise RuntimeError('gpud died while destroying context')
                        count = census(logpath)
                        if count is not None and count[1] >= i:
                            break
                        time.sleep(0.05)
                    else:
                        raise RuntimeError(f'gpud did not destroy contexts through {i}: {census(logpath)}')
                    if count[0] != i or count[1] != i or count[2] != 0:
                        raise RuntimeError(f'gpud context lifecycle imbalance at {i}: {count}')
                    rss = rss_kib(server.pid)
                    samples.append((i, rss))
                    print(f'cycles={i} created={count[0]} destroyed={count[1]} live={count[2]} rss={rss}', flush=True)
                warmup = next((sample for n, sample in samples if n == 200), samples[0][1])
                growth = samples[-1][1]['VmRSS'] - warmup['VmRSS']
                print(f'VTEST_CONTEXT_CHURN cycles={cycles} rss_growth_after_200_kib={growth} '
                      f'limit_kib={64 * 1024} result={"PASS" if growth <= 64 * 1024 else "FAIL"}', flush=True)
                if growth > 64 * 1024:
                    raise RuntimeError('per-context host RSS keeps growing after warmup')
            except Exception:
                print('GPUD_FAILURE_LOG_BEGIN', flush=True)
                print(logpath.read_text(errors='replace')[-8000:], flush=True)
                print('GPUD_FAILURE_LOG_END', flush=True)
                raise
            finally:
                server.terminate()
                try:
                    server.wait(10)
                except subprocess.TimeoutExpired:
                    server.kill()
                    server.wait()
    return 0


if __name__ == '__main__':
    if len(sys.argv) not in (2, 3):
        raise SystemExit(__doc__)
    raise SystemExit(main(Path(sys.argv[1]).resolve(), int(sys.argv[2]) if len(sys.argv) == 3 else 1000))
