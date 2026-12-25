#!/usr/bin/env python3
"""Direct scanout through the real PS5 backend against the host wlroots build
and the distro's lavapipe ICD. See direct-scanout-backend-host.c."""
import os
from pathlib import Path
import shlex
import subprocess

ROOT = Path(__file__).resolve().parents[2]
if os.environ.get('PS5WL_BUILD_ENV') != '1':
    os.execv(ROOT / 'env/run', [str(ROOT / 'env/run'), 'python3', __file__])
OUT = ROOT / 'build/host/direct-scanout-test'
OUT.mkdir(parents=True, exist_ok=True)
prefix = ROOT / 'build/host/sysroot'
if not (prefix / 'lib/libwlroots-0.20.so').exists():
    raise SystemExit('run deps/host/build.sh first (builds patched wlroots)')
icd_json = Path('/usr/share/vulkan/icd.d/lvp_icd.json')
icd = Path('/usr/lib/x86_64-linux-gnu/libvulkan_lvp.so')
if not icd_json.exists() or not icd.exists():
    raise SystemExit('install mesa-vulkan-drivers for the host scanout test')
env = dict(os.environ, PKG_CONFIG_PATH='',
           PKG_CONFIG_LIBDIR=f'{prefix}/lib/pkgconfig:{prefix}/share/pkgconfig:/usr/lib/x86_64-linux-gnu/pkgconfig',
           PATH=f'{prefix}/bin:' + os.environ['PATH'])
env.pop('PKG_CONFIG_SYSROOT_DIR', None)
gen = OUT / 'gen'
gen.mkdir(exist_ok=True)
xml = ROOT / 'compositor/src/backend/ps5/ps5-zc-scanout.xml'
def run(*args, **kw):
    print('+', shlex.join(map(str, args)), flush=True)
    return subprocess.run(list(map(str, args)), env=env, check=True, **kw)
for kind, name in (('server-header', 'ps5-zc-scanout-server-protocol.h'), ('client-header', 'ps5-zc-scanout-client-protocol.h'),
                   ('private-code', 'ps5-zc-scanout-protocol.c')):
    run('wayland-scanner', kind, xml, gen / name)
flags = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'wlroots-0.20', 'wayland-client', 'wayland-server', 'pixman-1'], env=env, text=True)
src = ROOT / 'compositor/src'
ps5 = src / 'backend/ps5'
test = OUT / 'direct-scanout-backend-host'
run('clang', '-g', '-O1', '-fno-omit-frame-pointer', '-fsanitize=address,undefined', '-DWLR_USE_UNSTABLE', '-D_GNU_SOURCE',
    '-DPS5WL_PS5=1', '-DPS5WL_POWER=0', '-I' + str(ROOT / 'compositor/tests/direct-scanout-include'), '-I' + str(gen),
    '-I' + str(ROOT / 'gpu-server/include'), '-I' + str(ROOT / 'gpu-server/vtest'), '-I' + str(ps5), '-I' + str(src),
    '-I' + str(ROOT / 'common/ps5log'), '-I' + str(prefix / 'include/wlroots-0.20'),
    '-I' + str(ROOT / 'build/host/sources/wlroots-0.20.2/include'),
    ROOT / 'compositor/tests/direct-scanout-backend-host.c',
    *(ps5 / name for name in ('backend.c', 'zc_scanout.c', 'direct_scanout.c', 'shown_pointer.c', 'display_thread.c', 'render_wait.c',
                              'guest_clock.c', 'video_recover.c', 'sysevent.c', 'profile_stats.c')),
    src / 'thread_hb.c', gen / 'ps5-zc-scanout-protocol.c',
    '-o', test, *shlex.split(flags), '-lvulkan', '-lm', '-ldl', '-lpthread', '-Wl,--export-dynamic', '-Wl,--wrap=wlr_vk_renderer_host_wait',
    '-Wl,-rpath,' + str(prefix / 'lib'))
env.update(PS5WL_NO_EXTERNAL_FD='true', PS5WL_VULKAN_LIBRARY=str(icd),
           VK_ICD_FILENAMES=str(icd_json), LD_LIBRARY_PATH=str(prefix / 'lib'),
           ASAN_OPTIONS='detect_leaks=0:abort_on_error=1', UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
# the guest at the display's size, then 1080p on a 2160p display
for height in ('1080', '2160'):
    env['PS5WL_TEST_DISPLAY_HEIGHT'] = height
    run(test, timeout=300)
