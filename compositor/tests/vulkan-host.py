#!/usr/bin/env python3
"""ASan build of the PS5 wlroots patches, exercised on fd-masked lavapipe."""
import importlib.util
import os
from pathlib import Path
import select
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
if os.environ.get('PS5WL_BUILD_ENV') != '1':
    os.execv(ROOT / 'env/run', [str(ROOT / 'env/run'), 'python3', __file__, *sys.argv[1:]])
OUT = ROOT / 'build/host/vulkan-test'
OUT.mkdir(parents=True, exist_ok=True)
spec = importlib.util.spec_from_file_location('ps5deps', ROOT / 'deps/ps5/build.py')
deps = importlib.util.module_from_spec(spec)
spec.loader.exec_module(deps)
deps.BUILD = OUT
src = deps.source('wlroots')
mesa = ROOT / 'build/mesa/sources/mesa-26.2.0'
icd = ROOT / 'build/host/venus/lib/libvulkan_lvp.so'
if not icd.exists() or not (mesa / 'include/vulkan/vulkan.h').exists():
    raise SystemExit('Build pinned Mesa host Venus/lavapipe first: env/run deps/mesa/build.sh host --driver venus')
prefix = ROOT / 'build/host/sysroot'
# Static wlroots resolves vk* through the same generated dispatch as the PS5
# compositor. No system loader, ICD, headers or Vulkan packages participate.
pc = OUT / 'pkgconfig'
pc.mkdir(exist_ok=True)
(pc / 'vulkan.pc').write_text(f'Name: vulkan\nDescription: pinned Mesa headers, test-owned Vulkan dispatch\nVersion: 1.4.354\nCflags: -I{mesa / "include"}\nLibs:\n')
env = dict(os.environ, CC='clang', CXX='clang++', PKG_CONFIG_PATH='',
           PKG_CONFIG_LIBDIR=f'{pc}:{prefix}/lib/pkgconfig:{prefix}/share/pkgconfig',
           PATH=f'{prefix}/bin:' + os.environ['PATH'])
env.pop('PKG_CONFIG_SYSROOT_DIR', None)
def run(*args, **kwargs):
    print('+', shlex.join(map(str, args)), flush=True)
    return subprocess.run(list(map(str, args)), env=env, check=True, **kwargs)
binary = OUT / 'wlroots'
run('meson', 'setup', binary, src, '--prefix=' + str(OUT / 'sysroot'), '--libdir=lib',
    '--default-library=static', '--buildtype=debug', '--wrap-mode=nofallback',
    '-Dauto_features=disabled', '-Dbackends=[]', '-Drenderers=vulkan', '-Dallocators=[]',
    '-Dsession=disabled', '-Dxwayland=disabled', '-Dexamples=false',
    '-Dcolor-management=disabled', '-Dlibliftoff=disabled', '-Dxcb-errors=disabled',
    '-Db_sanitize=address,undefined', *(['--reconfigure'] if (binary / 'build.ninja').exists() else []))
run('meson', 'compile', '-C', binary, '-j', os.environ.get('JOBS', '8'))
run('meson', 'install', '-C', binary, '--no-rebuild')
trampolines = OUT / 'vulkan-trampolines.c'
with trampolines.open('w') as output:
    run('python3', ROOT / 'compositor/tools/vulkan-trampolines.py',
        mesa / 'src/vulkan/registry/vk.xml', stdout=output)
env['PKG_CONFIG_LIBDIR'] = f'{OUT}/sysroot/lib/pkgconfig:' + env['PKG_CONFIG_LIBDIR']
flags = subprocess.check_output(['pkg-config', '--static', '--cflags', '--libs', 'wlroots-0.20'], env=env, text=True)
run('clang', '-g', '-O1', '-fno-omit-frame-pointer', '-fsanitize=address,undefined',
    '-DWLR_USE_UNSTABLE', '-I' + str(ROOT / 'gpu-server/include'),
    '-I' + str(src / 'include'),
    '-I' + str(ROOT / 'compositor/src/backend/ps5'), '-I' + str(ROOT / 'common/ps5log'),
    ROOT / 'compositor/tests/vulkan-host.c', ROOT / 'compositor/src/backend/ps5/renderer.c',
    ROOT / 'common/ps5log/ps5log.c', trampolines, '-pthread',
    '-o', OUT / 'vulkan-host', *shlex.split(flags), '-ldl', '-lm',
    '-Wl,-rpath,' + str(prefix / 'lib'))
protocol = src / 'protocol/wlr-screencopy-unstable-v1.xml'
run(prefix / 'bin/wayland-scanner', 'client-header', protocol, OUT / 'wlr-screencopy-unstable-v1-client-protocol.h')
run(prefix / 'bin/wayland-scanner', 'private-code', protocol, OUT / 'screencopy-protocol.c')
client_flags = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'wayland-client'], env=env, text=True)
run('clang', '-g', '-O1', '-fsanitize=address,undefined', '-I' + str(OUT),
    ROOT / 'compositor/tests/vulkan-host-capture.c', OUT / 'screencopy-protocol.c',
    '-o', OUT / 'capture', *shlex.split(client_flags), '-Wl,-rpath,' + str(prefix / 'lib'))
env.update(PS5WL_NO_EXTERNAL_FD='true', PS5WL_VULKAN_LIBRARY=str(icd),
           LD_LIBRARY_PATH=str(prefix / 'lib'),
           ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',
           UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
run(OUT / 'vulkan-host', timeout=90)
with tempfile.TemporaryDirectory(prefix='ps5wl-vulkan-') as runtime:
    env.update(XDG_RUNTIME_DIR=runtime, WAYLAND_DISPLAY='vulkan-test')
    for renderer in ('vulkan', 'pixman'):
        with (OUT / f'{renderer}-screencopy.log').open('w') as log:
            server = subprocess.Popen([str(OUT / 'vulkan-host'), '--serve', renderer],
                                      env=env, stdout=subprocess.PIPE, stderr=log, text=True)
            try:
                if not select.select([server.stdout], [], [], 15)[0]:
                    raise RuntimeError('renderer server did not become ready')
                if server.stdout.readline().strip() != 'READY':
                    raise RuntimeError(f'{renderer} server failed; see {log.name}')
                run(OUT / 'capture', OUT / f'{renderer}.ppm', timeout=15)
                if server.wait(timeout=15) != 0:
                    raise RuntimeError(f'{renderer} server failed; see {log.name}')
            finally:
                if server.poll() is None:
                    server.kill()
                    server.wait()
    gpu_image = (OUT / 'vulkan.ppm').read_bytes()
    cpu_image = (OUT / 'pixman.ppm').read_bytes()
    assert len(gpu_image) == len(cpu_image) == len(b'P6\n320 240\n255\n') + 320 * 240 * 3
    max_error = max(abs(a - b) for a, b in zip(gpu_image, cpu_image))
    assert max_error <= 2, f'screencopy RGB error {max_error}/255 exceeds 2'
    print(f'PASS: real Wayland screencopy Vulkan/pixman max RGB error={max_error}/255')
