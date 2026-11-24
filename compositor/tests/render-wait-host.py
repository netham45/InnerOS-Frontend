#!/usr/bin/env python3
"""render_wait.c on a real libwayland event loop: dispatch starvation before (the dispatch thread waits for the render) and after
(a worker waits), plus the failing mutant. See render-wait-host.c. Builds into build/pdisp-host."""
import os
from pathlib import Path
import shlex
import subprocess

ROOT = Path(__file__).resolve().parents[2]
if os.environ.get('PS5WL_BUILD_ENV') != '1':
    os.execv(ROOT / 'env/run', [str(ROOT / 'env/run'), 'python3', __file__])
OUT = ROOT / 'build/pdisp-host'
OUT.mkdir(exist_ok=True)
prefix = ROOT / 'build/host/sysroot'
env = dict(os.environ, PKG_CONFIG_PATH='', PKG_CONFIG_LIBDIR=f'{prefix}/lib/pkgconfig:{prefix}/share/pkgconfig',
           PATH=f'{prefix}/bin:' + os.environ['PATH'], ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',
           UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
wl = shlex.split(subprocess.check_output(['pkg-config', '--cflags', '--libs', 'wayland-server'], env=env, text=True))
BE = ROOT / 'compositor/src/backend/ps5'


def build(name, *defs):
    exe = OUT / name
    subprocess.run(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-D_GNU_SOURCE', '-g', '-O1', '-fsanitize=address,undefined',
                    *defs, '-I' + str(BE), ROOT / 'compositor/tests/render-wait-host.c', BE / 'render_wait.c', '-o', exe,
                    *wl, '-lpthread', '-Wl,-rpath,' + str(prefix / 'lib')], check=True, env=env)
    return exe


def run(exe, expect_fail=False, **extra):
    print('+', exe.name, flush=True)
    p = subprocess.run([str(exe)], env=dict(env, **extra), text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    print(p.stdout, end='')
    if expect_fail:
        assert p.returncode != 0, 'MUTANT SURVIVED'
        print(f'  -> rejected, exit status {p.returncode}')
    else:
        assert p.returncode == 0, f'FAILED {p.returncode}'


print('== after: worker thread waits ==')
run(build('render-wait-host'))
mutant = build('render-wait-host-inline', '-DRW_MUTANT_INLINE_WAIT')
print('== before (the mutant build = the dispatch thread waits), numbers only ==')
run(mutant, RW_REPORT_ONLY='1')
print('== before as a test: must be rejected ==')
run(mutant, expect_fail=True)
print('RENDER_WAIT_HOST_DRIVER PASS')
