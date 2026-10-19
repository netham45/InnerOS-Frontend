#!/usr/bin/env python3
"""Actual compositor ASan reproduction of Vulkan E3's first wl_shm clients.

Prerequisite: tests/vulkan-host.py built the patched ASan wlroots fixture;
clients/build.sh host built the same demo/simple-shm sources used on console.
"""
import os
from pathlib import Path
import shlex
import signal
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
if os.environ.get('PS5WL_BUILD_ENV') != '1':
    os.execv(ROOT / 'env/run', [str(ROOT / 'env/run'), 'python3', __file__, *sys.argv[1:]])
OUT = ROOT / 'build/host/vulkan-test'
prefix = ROOT / 'build/host/sysroot'
source = OUT / 'sources/wlroots'
direct_scanout = '--direct-scanout' in sys.argv[1:]
env = dict(os.environ, PKG_CONFIG_PATH='',
           PKG_CONFIG_LIBDIR=f'{OUT}/sysroot/lib/pkgconfig:{OUT}/pkgconfig:{prefix}/lib/pkgconfig:{prefix}/share/pkgconfig',
           LD_LIBRARY_PATH=str(prefix / 'lib'), PS5WL_NO_EXTERNAL_FD='true',
           PS5WL_VULKAN_LIBRARY=str(ROOT / 'build/host/venus/lib/libvulkan_lvp.so'),
           ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',
           UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1',
           WLR_BACKENDS='headless', WLR_RENDERER='vulkan', WLR_HEADLESS_OUTPUTS='1',
           WLR_SCENE_DISABLE_DIRECT_SCANOUT='0' if direct_scanout else '1')
env.pop('PKG_CONFIG_SYSROOT_DIR', None)
flags = shlex.split(subprocess.check_output(['pkg-config', '--static', '--cflags', '--libs',
                                           'wlroots-0.20', 'xkbcommon', 'ps5wl-pulse'], env=env, text=True))
command = ['clang', '-g', '-O1', '-fno-omit-frame-pointer', '-fsanitize=address,undefined',
           '-D_POSIX_C_SOURCE=200809L', '-DWLR_USE_UNSTABLE',
           '-I' + str(ROOT / 'gpu-server/include'), '-I' + str(source / 'include'),
           str(ROOT / 'compositor/tests/vulkan-compositor.c'), str(OUT / 'vulkan-trampolines.c'),
           str(ROOT / 'compositor/src/audio/audio.c'),
           '-o', str(OUT / 'vulkan-compositor'), '-Wl,--start-group', *flags, '-Wl,--end-group', '-ldl', '-lm',
           '-Wl,-rpath,' + str(prefix / 'lib')]
print('+', shlex.join(command), flush=True)
subprocess.run(command, env=env, check=True)
with tempfile.TemporaryDirectory(prefix='ps5wl-e3-') as runtime:
    env.update(XDG_RUNTIME_DIR=runtime, WAYLAND_DISPLAY='e3-test')
    demo = ROOT / 'build/host/clients/ps5wl-demo'
    with (OUT / 'compositor-first-client.log').open('w') as log:
        server = subprocess.Popen([str(OUT / 'vulkan-compositor'), '-d', 'e3-test',
                                   '-s', 'exec ' + shlex.quote(str(demo)) + ' --frames 120'],
                                  env=env, stdout=log, stderr=log)
        try:
            deadline = time.monotonic() + 10
            while not (Path(runtime) / 'e3-test').exists():
                if server.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError('compositor failed before readiness; see compositor-first-client.log')
                time.sleep(0.02)
            time.sleep(1)
            subprocess.run([str(OUT / 'capture'), str(OUT / 'compositor-demo.ppm')],
                           env=env, check=True, timeout=15)
            deadline = time.monotonic() + 15
            while 'client-exit frames=120 failed=0' not in (OUT / 'compositor-first-client.log').read_text():
                if server.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError('demo did not finish120 GPU-composited frames')
                time.sleep(0.02)
            subprocess.run([str(ROOT / 'build/host/clients/ps5wl-simple-shm'), '--frames', '90'],
                           env=env, check=True, timeout=15, stdout=log, stderr=log)
            assert server.poll() is None, 'compositor exited after wl_shm surface composition'
            server.send_signal(signal.SIGTERM)
            assert server.wait(timeout=10) == 0
        finally:
            if server.poll() is None:
                server.kill()
                server.wait()
log = (OUT / 'compositor-first-client.log').read_text()
assert 'client-exit frames=120 failed=0' in log
assert 'client-exit frames=90 failed=0' in log
assert ('Direct scan-out enabled' in log) == direct_scanout
from collections import Counter
image = (OUT / 'compositor-demo.ppm').read_bytes()
header, pixels = image.split(b'\n255\n', 1)
assert header == b'P6\n1280 720' and len(pixels) == 1280 * 720 * 3
colors = Counter(zip(pixels[0::3], pixels[1::3], pixels[2::3]))
# Demo paint()'s two checkerboard colors and title glyphs must reach output.
assert colors[(24, 36, 50)] > 1000 and colors[(28, 41, 56)] > 1000
assert colors[(118, 214, 255)] > 500
print('PASS actual compositor ASan: demo autostart120frames, first wl_shm capture, simple-shm90frames, clean shutdown')
