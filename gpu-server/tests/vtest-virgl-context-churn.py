#!/usr/bin/env python3
"""Stress paired Venus and virgl/Zink guest contexts in one gpud process.

Run on a Linux host with native EGL and a Vulkan ICD:
vtest-virgl-context-churn.py gpud-host [N=1000] opens both capsets per cycle.
Pass --devices with render-client to also churn real Vulkan devices in gpud.
The GL census and Venus core teardown log prove earlier generations finished.
"""
from collections import Counter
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
VENUS_DESTROY = re.compile(r'venus context destroyed id=\d+ resources_released=\d+ contexts=\d+')
DEVICE_CENSUS = re.compile(r'VENUS_DEVICE_CHURN completed=(\d+)')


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


def create_context(path, serial, capset):
    client = socket.socket(socket.AF_UNIX)
    client.settimeout(10)
    try:
        client.connect(str(path))
        name = f'churn-{serial}-{capset}\0'.encode()
        client.sendall(struct.pack('=II', len(name), 8) + name)
        packet(client, 11, [4])  # PROTOCOL_VERSION
        if struct.unpack('=III', receive(client, 12)) != (1, 11, 4):
            raise RuntimeError('bad vtest protocol version')
        packet(client, 17, [capset])  # CONTEXT_INIT, Venus=4 or virgl=1
        packet(client, 10)  # PING orders context init and detects refusal
        if struct.unpack('=II', receive(client, 8)) != (0, 10):
            raise RuntimeError(f'capset {capset} context creation failed')
        return client
    except BaseException:
        client.close()
        raise


def rss_kib(pid):
    values = {}
    for row in Path(f'/proc/{pid}/status').read_text().splitlines():
        if row.startswith(('VmRSS:', 'RssAnon:', 'RssFile:', 'RssShmem:')):
            key, value = row.split(':', 1)
            values[key] = int(value.strip().split()[0])
    return values

def native_counts(pid):
    proc = Path(f'/proc/{pid}')
    return {'fds': len(list((proc / 'fd').iterdir())),
            'threads': len(list((proc / 'task').iterdir())),
            'maps': len((proc / 'maps').read_text().splitlines())}

def map_census(pid):
    sizes = Counter()
    for line in Path(f'/proc/{pid}/maps').read_text().splitlines():
        fields = line.split(maxsplit=5)
        start, end = (int(value, 16) for value in fields[0].split('-'))
        label = fields[5] if len(fields) == 6 else '(anonymous)'
        if label == '(anonymous)':
            label += f' {((end - start) + 1023) // 1024}KiB'
        sizes[label] += 1
    return sizes



def main(executable, cycles, device_churn=False):
    with tempfile.TemporaryDirectory(prefix='winevenus-ctx-churn-', dir=ROOT / 'build/gpud') as scratch:
        work = Path(scratch)
        logpath = work / 'gpud.log'
        env = dict(os.environ)
        env['PS5WL_GPUD_TEST_VIRGL'] = '1'
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        # The PS5 runs Zink. Hosts where its Vulkan ICD refuses Zink can use
        # llvmpipe to exercise vrend/EGL and paired Venus teardown.
        env['GALLIUM_DRIVER'] = os.environ.get('PS5WL_GPUD_TEST_DRIVER', 'zink')
        env.setdefault('VK_LOADER_DEBUG', 'error,warn')
        env.setdefault('MESA_DEBUG', 'context')
        sanitized = 'ASAN_OPTIONS' in env
        with logpath.open('w') as server_log:
            command = ([str(executable), '--churn', str(work / 'vtest'),
                        str(work / 'render'), str(cycles)] if device_churn else
                       [str(executable), str(work / 'vtest'), str(work / 'render')])
            server = subprocess.Popen(command, env=env, stdout=server_log, stderr=server_log)
            try:
                for _ in range(200):
                    if (work / 'vtest').exists():
                        break
                    if server.poll() is not None:
                        raise RuntimeError('gpud exited before vtest: ' + logpath.read_text(errors='replace')[-3000:])
                    time.sleep(0.05)
                else:
                    raise RuntimeError('gpud vtest socket did not appear')
                samples = [(0, rss_kib(server.pid), native_counts(server.pid))]
                maps_at_200 = None
                print(f'cycles=0 rss={samples[0][1]} native={samples[0][2]}', flush=True)
                for i in range(1, cycles + 1):
                    venus = create_context(work / 'vtest', i, 4)
                    try:
                        create_context(work / 'vtest', i, 1).close()
                    finally:
                        venus.close()
                    if i % 100:
                        continue
                    deadline = time.monotonic() + 20
                    while time.monotonic() < deadline:
                        if server.poll() is not None:
                            raise RuntimeError('gpud died while destroying context')
                        text = logpath.read_text(errors='replace')
                        found = CENSUS.findall(text)
                        count = tuple(map(int, found[-1])) if found else None
                        venus_destroyed = len(VENUS_DESTROY.findall(text))
                        found_devices = DEVICE_CENSUS.findall(text)
                        device_completed = int(found_devices[-1]) if found_devices else 0
                        if count is not None and count[1] >= i and venus_destroyed >= i + device_completed:
                            break
                        time.sleep(0.05)
                    else:
                        raise RuntimeError(f'gpud did not destroy contexts through {i}: '
                                           f'GL={count} Venus={venus_destroyed}')
                    if count[0] != i or count[1] != i or count[2] != 0 or (
                            not device_churn and venus_destroyed != i):
                        raise RuntimeError(f'gpud context lifecycle imbalance at {i}: '
                                           f'GL={count} Venus={venus_destroyed}')
                    rss = rss_kib(server.pid)
                    native = native_counts(server.pid)
                    samples.append((i, rss, native))
                    print(f'cycles={i} gl={count} venus={venus_destroyed} '
                          f'rss={rss} native={native}', flush=True)
                    if i == 200:
                        maps_at_200 = map_census(server.pid)
                if device_churn:
                    deadline = time.monotonic() + 240
                    while time.monotonic() < deadline:
                        if server.poll() is not None:
                            raise RuntimeError('gpud exited during Vulkan-device teardown')
                        text = logpath.read_text(errors='replace')
                        found_devices = DEVICE_CENSUS.findall(text)
                        if found_devices and int(found_devices[-1]) == cycles and (
                                len(VENUS_DESTROY.findall(text)) >= 2 * cycles):
                            break
                        time.sleep(0.05)
                    else:
                        raise RuntimeError(f'VkDevice churn incomplete: '
                                           f'completed={found_devices[-1] if found_devices else 0}')
                    samples[-1] = (cycles, rss_kib(server.pid), native_counts(server.pid))
                    print(f'VENUS_DEVICE_CHURN devices={cycles} completed={found_devices[-1]}', flush=True)
                warmup = next(((sample, native) for n, sample, native in samples if n == 200),
                              samples[0][1:])
                growth = samples[-1][1]['VmRSS'] - warmup[0]['VmRSS']
                native_delta = {key: samples[-1][2][key] - warmup[1][key]
                                for key in ('fds', 'threads', 'maps')}
                # ASan deliberately retains freed allocations and their VMAs.
                # Its leak verdict comes after process exit, not from RSS/maps.
                ok = native_delta['fds'] <= 0 and native_delta['threads'] <= 0 and (
                    sanitized or (growth <= 64 * 1024 and native_delta['maps'] <= 0))
                print(f'VTEST_CONTEXT_CHURN cycles={cycles} rss_growth_after_200_kib={growth} '
                      f'native_delta_after_200={native_delta} sanitized={sanitized} '
                      f'limit_kib={64 * 1024} result={"PASS" if ok else "FAIL"}', flush=True)
                if maps_at_200:
                    diff = map_census(server.pid) - maps_at_200
                    print('mapping_growth_after_200=' + str(diff.most_common(12)), flush=True)
                if not ok:
                    raise RuntimeError('per-context host RSS, fd, thread, or mapping growth')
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
                text = logpath.read_text(errors='replace')
                if 'ERROR: LeakSanitizer' in text or 'ERROR: AddressSanitizer' in text:
                    print('GPUD_SANITIZER_REPORT_BEGIN', flush=True)
                    print(text[-12000:], flush=True)
                    print('GPUD_SANITIZER_REPORT_END', flush=True)
                if sanitized and ('ERROR: LeakSanitizer' in text or
                                  'ERROR: AddressSanitizer' in text or server.returncode):
                    raise RuntimeError(f'gpud sanitizer failure (exit {server.returncode})')
    return 0


if __name__ == '__main__':
    if len(sys.argv) not in (2, 3, 4) or (len(sys.argv) == 4 and sys.argv[3] != '--devices'):
        raise SystemExit(__doc__)
    raise SystemExit(main(Path(sys.argv[1]).resolve(), int(sys.argv[2]) if len(sys.argv) >= 3 else 1000,
                          len(sys.argv) == 4))
