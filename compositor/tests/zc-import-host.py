#!/usr/bin/env python3
"""Zink-rendered guest image -> Mesa GL interop export -> patched wlroots Vulkan
import and render pass, natively on the host (ASan). Lavapipe is only the host
test driver. Needs build/mesa/host-zink (see gpu-server/tests/zink-scanout-
export-host.sh) and the host lavapipe ICD."""
import importlib.util
import os
from pathlib import Path
import shlex
import subprocess

ROOT = Path(__file__).resolve().parents[2]
if os.environ.get('PS5WL_BUILD_ENV') != '1':
    os.execv(ROOT / 'env/run', [str(ROOT / 'env/run'), 'python3', __file__])
OUT = ROOT / 'build/host/vulkan-test'
OUT.mkdir(parents=True, exist_ok=True)
spec = importlib.util.spec_from_file_location('ps5deps', ROOT / 'deps/ps5/build.py')
deps = importlib.util.module_from_spec(spec)
spec.loader.exec_module(deps)
deps.BUILD = OUT
src = deps.source('wlroots')  # re-patched when patches change
mesa = ROOT / 'build/mesa/sources/mesa-26.2.0'
icd = ROOT / 'build/mesa/host-lavapipe/sysroot/lib/libvulkan_lvp.so'
zink = ROOT / 'build/mesa/host-zink/sysroot'
prefix = ROOT / 'build/host/sysroot'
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
libdrm = ROOT / 'build/host/deps/libdrm'
exe = OUT / 'zc-import-host'
run('clang', '-g', '-O1', '-fno-omit-frame-pointer', '-fsanitize=address,undefined', '-DWLR_USE_UNSTABLE',
    '-I' + str(ROOT / 'gpu-server/include'), '-I' + str(ROOT / 'gpu-server/vtest'), '-I' + str(ROOT / 'compositor/src/backend/ps5'),
    '-I' + str(src / 'include'), '-I' + str(zink / 'include'), '-I' + str(mesa / 'include'),
    ROOT / 'compositor/tests/zc-import-host.c', trampolines, '-o', exe, *shlex.split(flags),
    '-L' + str(zink / 'lib'), '-L' + str(libdrm), '-lEGL', '-lGL', '-ldl', '-lm',
    '-Wl,--export-dynamic', '-Wl,-rpath,' + str(zink / 'lib'), '-Wl,-rpath,' + str(libdrm),
    '-Wl,-rpath-link,' + str(libdrm), '-Wl,-rpath,' + str(prefix / 'lib'))
shim = ROOT / 'build/host-tests/zink'
env.update(PS5WL_NO_EXTERNAL_FD='true', PS5WL_VULKAN_LIBRARY=str(icd), ZINK_TEST_ICD=str(icd),
           LD_LIBRARY_PATH=':'.join([str(shim), str(icd.parent), str(prefix / 'lib'), str(libdrm), str(zink / 'lib')]),
           EGL_PLATFORM='surfaceless', MESA_LOADER_DRIVER_OVERRIDE='zink', LIBGL_ALWAYS_SOFTWARE='1',
           ASAN_OPTIONS='detect_leaks=0:abort_on_error=1', UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
run(exe, timeout=300)
