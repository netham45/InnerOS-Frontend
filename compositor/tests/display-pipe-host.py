#!/usr/bin/env python3
"""Host proof of the display-pipe instrumentation (compositor/src/backend/ps5/display_pipe.{h,c}, meson -Ddisplay_pipe=true):

  1. display-pipe-host.c   unit test of the module on explicit fake stamps (+ three failing mutants, each must abort),
  2. zc-scanout-host.c     with -DPS5WL_DISPLAY_PIPE=1: the real zc_scanout.c hooks driven by a real wayland client on short real
                           sleeps (+ two failing mutants, each must abort),
  3. knob OFF              zc_scanout.c compiled with the knob off contains no display-pipe symbol (nm); the knob-ON object does;
                           the existing zc-scanout-host test still passes with the knob off (no display_pipe.c linked).

Builds only into build/pdisp-host (the patched wlroots/lavapipe sysroot of build/host/vulkan-test is read, never written;
run compositor/tests/zc-import-host.py once if it is missing). Run: compositor/tests/display-pipe-host.py"""
import os
from pathlib import Path
import shlex
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
if os.environ.get('PS5WL_BUILD_ENV') != '1':
    os.execv(ROOT / 'env/run', [str(ROOT / 'env/run'), 'python3', __file__])
SYS = ROOT / 'build/host/vulkan-test'          # read-only: patched wlroots + trampolines
OUT = ROOT / 'build/pdisp-host'
OUT.mkdir(exist_ok=True)
if not (SYS / 'sysroot/lib/libwlroots-0.20.a').exists():
    raise SystemExit('run compositor/tests/zc-import-host.py first (it builds the patched wlroots)')
mesa = ROOT / 'build/mesa/sources/mesa-26.2.0'
icd = ROOT / 'build/mesa/host-lavapipe/sysroot/lib/libvulkan_lvp.so'
prefix = ROOT / 'build/host/sysroot'
libdrm = ROOT / 'build/host/deps/libdrm'
pc = SYS / 'pkgconfig'
env = dict(os.environ, PKG_CONFIG_PATH='',
           PKG_CONFIG_LIBDIR=f'{SYS}/sysroot/lib/pkgconfig:{pc}:{prefix}/lib/pkgconfig:{prefix}/share/pkgconfig',
           PATH=f'{prefix}/bin:' + os.environ['PATH'])
env.pop('PKG_CONFIG_SYSROOT_DIR', None)
BE = ROOT / 'compositor/src/backend/ps5'
TESTS = ROOT / 'compositor/tests'


def run(*args, expect_fail=False, **kw):
    print('+', shlex.join(map(str, args)), flush=True)
    p = subprocess.run(list(map(str, args)), env=kw.pop('env', env), text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kw)
    if expect_fail:
        if p.returncode == 0:
            print(p.stdout)
            raise SystemExit('MUTANT SURVIVED: the test passed with a defect injected')
        last = [l for l in p.stdout.splitlines() if 'ssertion' in l or 'ERROR' in l or 'Abort' in l]
        print(f'  -> rejected, exit status {p.returncode}: {last[-1] if last else p.stdout.splitlines()[-1]}', flush=True)
        return p
    if p.returncode:
        print(p.stdout)
        raise SystemExit(f'FAILED exit {p.returncode}')
    return p


# ---- 1. unit test of the module on fake stamps ----
wl = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'wayland-server'], env=env, text=True)
san = ['-g', '-O1', '-fno-omit-frame-pointer', '-fsanitize=address,undefined']
unit_env = dict(env, ASAN_OPTIONS='detect_leaks=0:abort_on_error=1', UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')


def build_unit(name, *defs):
    exe = OUT / name
    run('clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-D_GNU_SOURCE', '-DPS5WL_DISPLAY_PIPE=1', *san, *defs,
        '-I' + str(BE), '-I' + str(ROOT / 'common/ps5log'), TESTS / 'display-pipe-host.c', BE / 'display_pipe.c',
        '-o', exe, *shlex.split(wl), '-lpthread', '-Wl,-rpath,' + str(prefix / 'lib'))
    return exe


print('== unit test, normal build ==', flush=True)
print(run(build_unit('display-pipe-unit'), env=unit_env).stdout, end='')
for mutant in ('NO_RENDER_END', 'NO_FLIP', 'SWAP_STAMPS'):
    print(f'== unit test, mutant PDISP_MUTANT_{mutant} ==', flush=True)
    run(build_unit('display-pipe-unit-' + mutant.lower(), f'-DPDISP_MUTANT_{mutant}'), env=unit_env, expect_fail=True)

# ---- 2. the real zc_scanout.c hooks through zc-scanout-host.c ----
gen = OUT / 'gen'
gen.mkdir(exist_ok=True)
xml = BE / 'ps5-zc-scanout.xml'
for kind, name in (('server-header', 'ps5-zc-scanout-server-protocol.h'), ('client-header', 'ps5-zc-scanout-client-protocol.h'),
                   ('private-code', 'ps5-zc-scanout-protocol.c')):
    run('wayland-scanner', kind, xml, gen / name)
flags = subprocess.check_output(['pkg-config', '--static', '--cflags', '--libs', 'wlroots-0.20', 'wayland-client'], env=env, text=True)
src = SYS / 'sources/wlroots'
inc = ['-I' + str(gen), '-I' + str(ROOT / 'gpu-server/include'), '-I' + str(ROOT / 'gpu-server/vtest'), '-I' + str(BE),
       '-I' + str(ROOT / 'compositor/src'), '-I' + str(ROOT / 'common/ps5log'), '-I' + str(src / 'include'), '-I' + str(mesa / 'include')]
base = ['-DWLR_USE_UNSTABLE', '-D_GNU_SOURCE', '-DPS5WL_PS5=1', '-DPS5WL_ZC_TRACE=1']
link = ['-Wl,--wrap=wlr_output_schedule_frame', '-lm', '-ldl', '-lpthread', '-Wl,--export-dynamic',
        '-Wl,-rpath,' + str(prefix / 'lib'), '-Wl,-rpath,' + str(libdrm)]
run_env = dict(env, PS5WL_NO_EXTERNAL_FD='true', PS5WL_VULKAN_LIBRARY=str(icd),
               LD_LIBRARY_PATH=':'.join([str(icd.parent), str(prefix / 'lib'), str(libdrm)]),
               ASAN_OPTIONS='detect_leaks=0:abort_on_error=1', UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')


def build_zc(name, pdisp, *defs):
    exe = OUT / name
    run('clang', *san, *base, f'-DPS5WL_DISPLAY_PIPE={1 if pdisp else 0}', *defs, *inc,
        TESTS / 'zc-scanout-host.c', BE / 'zc_scanout.c', BE / 'guest_clock.c', *([BE / 'display_pipe.c'] if pdisp else []),
        gen / 'ps5-zc-scanout-protocol.c', SYS / 'vulkan-trampolines.c', '-o', exe, *shlex.split(flags), *link)
    return exe


print('== zc-scanout-host with the knob ON, normal build ==', flush=True)
print(run(build_zc('zc-scanout-host-on', True), env=run_env, timeout=300).stdout, end='')
for mutant in ('NO_RENDER_END', 'SWAP_STAMPS'):
    print(f'== zc-scanout-host with the knob ON, mutant PDISP_MUTANT_{mutant} ==', flush=True)
    run(build_zc('zc-scanout-host-on-' + mutant.lower(), True, f'-DPDISP_MUTANT_{mutant}'), env=run_env, timeout=300, expect_fail=True)

# ---- 3. knob OFF: nothing compiled in; the existing test unchanged ----
print('== knob OFF ==', flush=True)
for label, defs in (('off-explicit', ['-DPS5WL_DISPLAY_PIPE=0']), ('off-undefined', []), ('on-control', ['-DPS5WL_DISPLAY_PIPE=1'])):
    obj = OUT / f'zc_scanout-{label}.o'
    run('clang', '-c', *san, *base, *defs, *inc, BE / 'zc_scanout.c', '-o', obj, *shlex.split(flags))
    syms = subprocess.check_output(['nm', obj], text=True)
    hits = sorted({l.split()[-1] for l in syms.splitlines() if 'pdisp' in l.lower()})
    print(f'  nm zc_scanout-{label}.o: {len(hits)} display-pipe symbols {hits}', flush=True)
    if label.startswith('off') and hits:
        raise SystemExit('knob OFF but the object references display-pipe symbols')
    if label == 'on-control' and not hits:
        raise SystemExit('control build has no hook symbols: the nm check proves nothing')
print(run(build_zc('zc-scanout-host-off', False), env=run_env, timeout=300).stdout, end='')
for mutant in ('NO_COMPLETE', 'STALE_SEQ'):
    print(f'== zc-scanout-host (knob OFF), render-completion mutant ZCRW_MUTANT_{mutant} ==', flush=True)
    run(build_zc('zc-scanout-host-off-' + mutant.lower(), False, f'-DZCRW_MUTANT_{mutant}'), env=run_env, timeout=300, expect_fail=True)
print('DISPLAY_PIPE_HOST PASS')
