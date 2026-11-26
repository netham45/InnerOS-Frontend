#!/usr/bin/env python3
"""ps5_zc_scanout Wayland global vs a real wayland client: several live images,
flips between them, transient EAGAIN. See zc-scanout-host.c. Reuses the patched
wlroots + lavapipe build of zc-import-host.py (Lavapipe is only the host driver)."""
import importlib.util
import os
from pathlib import Path
import shlex
import subprocess

ROOT = Path(__file__).resolve().parents[2]
if os.environ.get('PS5WL_BUILD_ENV') != '1':
    os.execv(ROOT / 'env/run', [str(ROOT / 'env/run'), 'python3', __file__])
OUT = ROOT / 'build/host/vulkan-test'
exe = OUT / 'zc-import-host'
if not (OUT / 'sysroot/lib/libwlroots-0.20.a').exists():
    raise SystemExit('run compositor/tests/zc-import-host.py first (it builds the patched wlroots)')
mesa = ROOT / 'build/mesa/sources/mesa-26.2.0'
icd = ROOT / 'build/mesa/host-lavapipe/sysroot/lib/libvulkan_lvp.so'
prefix = ROOT / 'build/host/sysroot'
libdrm = ROOT / 'build/host/deps/libdrm'
pc = OUT / 'pkgconfig'
env = dict(os.environ, PKG_CONFIG_PATH='',
           PKG_CONFIG_LIBDIR=f'{OUT}/sysroot/lib/pkgconfig:{pc}:{prefix}/lib/pkgconfig:{prefix}/share/pkgconfig',
           PATH=f'{prefix}/bin:' + os.environ['PATH'])
env.pop('PKG_CONFIG_SYSROOT_DIR', None)
gen = OUT / 'zc-scanout-gen'
gen.mkdir(exist_ok=True)
xml = ROOT / 'compositor/src/backend/ps5/ps5-zc-scanout.xml'
def run(*args, **kw):
    print('+', shlex.join(map(str, args)), flush=True)
    return subprocess.run(list(map(str, args)), env=env, check=True, **kw)
for kind, name in (('server-header', 'ps5-zc-scanout-server-protocol.h'), ('client-header', 'ps5-zc-scanout-client-protocol.h'),
                   ('private-code', 'ps5-zc-scanout-protocol.c')):
    run('wayland-scanner', kind, xml, gen / name)
flags = subprocess.check_output(['pkg-config', '--static', '--cflags', '--libs', 'wlroots-0.20', 'wayland-client'], env=env, text=True)
src = ROOT / 'build/host/vulkan-test/sources/wlroots'
test = OUT / 'zc-scanout-host'
run('clang', '-g', '-O1', '-fno-omit-frame-pointer', '-fsanitize=address,undefined', '-DWLR_USE_UNSTABLE', '-D_GNU_SOURCE',
    '-DPS5WL_PS5=1', '-DPS5WL_ZC_TRACE=1', '-I' + str(gen), '-I' + str(ROOT / 'gpu-server/include'), '-I' + str(ROOT / 'gpu-server/vtest'),
    '-I' + str(ROOT / 'compositor/src/backend/ps5'), '-I' + str(ROOT / 'compositor/src'), '-I' + str(ROOT / 'common/ps5log'),
    '-I' + str(src / 'include'), '-I' + str(mesa / 'include'),
    ROOT / 'compositor/tests/zc-scanout-host.c', ROOT / 'compositor/src/backend/ps5/zc_scanout.c', gen / 'ps5-zc-scanout-protocol.c',
    OUT / 'vulkan-trampolines.c', '-o', test, *shlex.split(flags),
    '-Wl,--wrap=wlr_output_schedule_frame', '-lm', '-ldl', '-lpthread', '-Wl,--export-dynamic',
    '-Wl,-rpath,' + str(prefix / 'lib'), '-Wl,-rpath,' + str(libdrm))
env.update(PS5WL_NO_EXTERNAL_FD='true', PS5WL_VULKAN_LIBRARY=str(icd),
           LD_LIBRARY_PATH=':'.join([str(icd.parent), str(prefix / 'lib'), str(libdrm)]),
           ASAN_OPTIONS='detect_leaks=0:abort_on_error=1', UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
run(test, timeout=300)
