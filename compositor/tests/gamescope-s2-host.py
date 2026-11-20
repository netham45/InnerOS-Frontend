#!/usr/bin/env python3
"""Host-only PS5 compositor analogue: nested-gamescope globals with concurrent S2 dma-buf on Vulkan.

Uses lavapipe, not PS5 RADV; the console hardware row remains unproven.
Requires the built host wlroots Vulkan fixture and compositor/client test binaries.
"""
import os
from pathlib import Path
import select
import shlex
import signal
import subprocess
import sys
import tempfile
import time
from collections import Counter

ROOT = Path(__file__).resolve().parents[2]
if os.environ.get('PS5WL_BUILD_ENV') != '1':
    os.execv(ROOT / 'env/run', [str(ROOT / 'env/run'), 'python3', __file__])
OUT = ROOT / 'build/host/vulkan-test'
prefix = ROOT / 'build/host/sysroot'
source = OUT / 'sources/wlroots'
env = dict(os.environ, PKG_CONFIG_PATH='',
           PKG_CONFIG_LIBDIR=f'{OUT}/sysroot/lib/pkgconfig:{OUT}/pkgconfig:{prefix}/lib/pkgconfig:{prefix}/share/pkgconfig',
           LD_LIBRARY_PATH=str(prefix / 'lib'), PS5WL_NO_EXTERNAL_FD='true',
           PS5WL_VULKAN_LIBRARY=str(ROOT / 'build/host/venus/lib/libvulkan_lvp.so'),
           ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',
           UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1',
           WLR_BACKENDS='headless', WLR_RENDERER='vulkan', WLR_HEADLESS_OUTPUTS='1',
           WLR_SCENE_DISABLE_DIRECT_SCANOUT='1')
env.pop('PKG_CONFIG_SYSROOT_DIR', None)
flags = shlex.split(subprocess.check_output(['pkg-config', '--static', '--cflags', '--libs',
                                             'wlroots-0.20', 'xkbcommon', 'ps5wl-pulse'], env=env, text=True))
server_exe = OUT / 'gamescope-s2-compositor'
subprocess.run(['clang', '-g', '-O1', '-fno-omit-frame-pointer', '-fsanitize=address,undefined',
                '-D_POSIX_C_SOURCE=200809L', '-DWLR_USE_UNSTABLE',
                '-I' + str(ROOT / 'gpu-server/include'), '-I' + str(source / 'include'),
                str(ROOT / 'compositor/tests/vulkan-compositor.c'), str(OUT / 'vulkan-trampolines.c'),
                *[str(ROOT / 'compositor/src' / name) for name in
                  ('audio/audio.c', 'keyroute.c', 'session.c', 'session_cmd.c', 'quitprompt.c')],
                '-o', str(server_exe),
                '-Wl,--start-group', *flags, '-Wl,--end-group', '-ldl', '-lm',
                '-Wl,-rpath,' + str(prefix / 'lib')], env=env, check=True)

with tempfile.TemporaryDirectory(prefix='gamescope-s2-', dir=OUT) as runtime:
    env.update(XDG_RUNTIME_DIR=runtime, WAYLAND_DISPLAY='gamescope-s2')
    log_path = OUT / 'gamescope-s2-compositor.log'
    image_path = OUT / 'gamescope-s2.ppm'
    with log_path.open('w') as log:
        server = subprocess.Popen([str(server_exe), '-d', env['WAYLAND_DISPLAY']], env=env,
                                  stdout=log, stderr=log)
        try:
            deadline = time.monotonic() + 10
            while not (Path(runtime) / env['WAYLAND_DISPLAY']).exists():
                if server.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError(f'Vulkan compositor startup failed: {log_path}')
                time.sleep(0.02)
            dmabuf = subprocess.Popen([str(ROOT / 'build/host/clients/tests/client-dmabuf')],
                                      env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                      stderr=log)
            try:
                # read(2), not buffered readline: wait for the S2 feedback and live buffer
                # before opening a second, gamescope-like protocol client on this compositor.
                status = bytearray()
                deadline = time.monotonic() + 20
                while b'dmabuf-ready\n' not in status:
                    if not select.select([dmabuf.stdout], [], [], max(0, deadline - time.monotonic()))[0]:
                        raise RuntimeError('S2 client did not create its buffer')
                    chunk = os.read(dmabuf.stdout.fileno(), 4096)
                    if not chunk:
                        raise RuntimeError(f'S2 client exited early: {status.decode(errors="replace")}')
                    status.extend(chunk)
                report = status.decode()
                print(report, end='')
                assert 'FAIL' not in report and 'dmabuf-global version=4' in report
                assert 'feedback main_device=0xe280 target_device=0xe280' in report
                assert all('negative-ok ' + case in report for case in
                           ('tiled-modifier', 'two-planes', 'unoffered-format'))
                game = subprocess.run([str(ROOT / 'build/host/compositor/gamescope-protocols')],
                                      env=env, capture_output=True, text=True, timeout=30)
                print(game.stdout, end='')
                print(game.stderr, end='', file=sys.stderr)
                assert game.returncode == 0 and 'RESULT failures=0' in game.stdout
                assert server.poll() is None, 'compositor exited during concurrent protocol clients'
                subprocess.run([str(OUT / 'capture'), str(image_path)], env=env, check=True, timeout=15)
                header, pixels = image_path.read_bytes().split(b'\n255\n', 1)
                assert header == b'P6\n1280 720' and len(pixels) == 1280 * 720 * 3
                colors = Counter(zip(pixels[0::3], pixels[1::3], pixels[2::3]))
                assert colors[(200, 40, 40)] == 256 * 192 // 2
                assert colors[(40, 200, 90)] == 256 * 192 // 2
                dmabuf.stdin.write(b'quit\n'); dmabuf.stdin.flush()
                assert dmabuf.wait(timeout=10) == 0
            finally:
                if dmabuf.poll() is None:
                    dmabuf.kill(); dmabuf.wait()
            server.send_signal(signal.SIGTERM)
            assert server.wait(timeout=10) == 0
        finally:
            if server.poll() is None:
                server.kill(); server.wait()
print('PASS host Vulkan PS5 analogue: S2 feedback + linear pixels and three nested-gamescope protocols concurrently (RADV console row pending)')
