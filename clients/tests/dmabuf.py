#!/usr/bin/env python3
"""linux-dmabuf over shared memory (S2) against the real ps5wl compositor (headless, pixman): the feedback names the Linux render node, a LINEAR "dma-buf" (a memfd, a guest blob's
stand-in) is composited with its stride and offset honoured, a repaint of the same descriptor reaches the screen, and unsupported buffers are answered with `failed`."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
BUILD = ROOT / 'build/host'
if os.environ.get('PS5WL_BUILD_ENV') != '1':
    os.execv(ROOT / 'env/run', [str(ROOT / 'env/run'), 'python3', __file__, *sys.argv[1:]])
COLOR_A, COLOR_B = (200, 40, 40), (40, 200, 90)
W, H = 256, 192


def read_ppm(path):
    data = Path(path).read_bytes()
    header, rest = data.split(b'\n255\n', 1)
    magic, size = header.split(b'\n')
    width, height = map(int, size.split())
    assert magic == b'P6' and len(rest) == width * height * 3, (magic, size, len(rest))
    return width, height, rest


def count(ppm, color):
    width, height, pixels = ppm
    pattern = bytes(color)
    return sum(1 for i in range(0, len(pixels), 3) if pixels[i:i + 3] == pattern)


def run(offset, label):
    artifacts = BUILD / 'clients/evidence'
    artifacts.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='dmabuf-', dir=BUILD) as runtime:
        env = dict(os.environ, XDG_RUNTIME_DIR=runtime, WAYLAND_DISPLAY='ps5wl-dmabuf-test', WLR_RENDERER='pixman',
                   LD_LIBRARY_PATH=str(BUILD / 'sysroot/lib'), XKB_CONFIG_ROOT=str(BUILD / 'sysroot/share/xkeyboard-config-2'))
        with (artifacts / f'dmabuf-{label}-compositor.log').open('w+') as server_log:
            server = subprocess.Popen([str(BUILD / 'compositor/ps5wl'), '-b', 'headless', '-d', env['WAYLAND_DISPLAY']],
                                      env=env, stdout=server_log, stderr=server_log)
            client = None
            try:
                deadline = time.monotonic() + 15
                while not (Path(runtime) / env['WAYLAND_DISPLAY']).exists():
                    assert server.poll() is None and time.monotonic() < deadline, 'compositor failed to open its socket'
                    time.sleep(0.05)
                time.sleep(1)
                client = subprocess.Popen([str(BUILD / 'clients/tests/client-dmabuf'), str(offset)], env=env, stdin=subprocess.PIPE,
                                          stdout=subprocess.PIPE, text=True)
                lines = []
                deadline = time.monotonic() + 15
                while True:
                    line = client.stdout.readline()
                    assert line, f'client ended early: {lines}'
                    lines.append(line.rstrip())
                    if line.startswith('dmabuf-ready'):
                        break
                    assert time.monotonic() < deadline and 'FAIL' not in line, lines
                print('\n'.join(lines))
                assert 'feedback main_device=0xe280' in '\n'.join(lines)
                for what in ('tiled-modifier', 'two-planes', 'unoffered-format'):
                    assert f'negative-ok {what}' in lines, (what, lines)
                time.sleep(0.5)

                def shot(name):
                    prefix = artifacts / f'dmabuf-{label}-{name}'
                    # client-exercise's `capture` asserts that two screenshots of a changing screen differ; a steady window fails that last assert, after both files are
                    # written: the first screenshot is the evidence, the exit status is not.
                    subprocess.run([str(BUILD / 'clients/tests/client-exercise'), 'capture', str(prefix)], env=env, timeout=20, stderr=subprocess.DEVNULL)
                    return read_ppm(f'{prefix}-before.ppm')
                first = shot('first')
                a, b = count(first, COLOR_A), count(first, COLOR_B)
                print(f'{label}: first frame colorA={a} colorB={b} (expect {W * H // 2} each)')
                assert a == W * H // 2 and b == W * H // 2, (a, b)
                client.stdin.write('swap\n'); client.stdin.flush()
                assert client.stdout.readline().startswith('dmabuf-swapped 1')
                time.sleep(0.5)
                second = shot('second')
                width, height, pixels = second
                # the halves exchanged: find a color-A pixel and a color-B pixel, A must now be to the right of B
                a2 = [i // 3 % width for i in range(0, len(pixels), 3) if pixels[i:i + 3] == bytes(COLOR_A)]
                b2 = [i // 3 % width for i in range(0, len(pixels), 3) if pixels[i:i + 3] == bytes(COLOR_B)]
                assert len(a2) == W * H // 2 and len(b2) == W * H // 2 and min(a2) > max(b2) - 1, (len(a2), len(b2))
                print(f'{label}: after the repaint colorA is the right half')
                client.stdin.write('quit\n'); client.stdin.flush()
                assert client.wait(timeout=10) == 0
            finally:
                if client and client.poll() is None:
                    client.kill()
                    client.wait()
                if server.poll() is None:
                    server.terminate()
                    try:
                        server.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        server.kill()
                        server.wait()
            server_log.seek(0)
            log = server_log.read()
            assert 'linux-dmabuf (host memory) unavailable' not in log, log


run(0, 'offset0')
run(4096, 'offset4096')
print('PASS linux-dmabuf over host memory: feedback, linear import with stride and offset, repaint, negative cases')
