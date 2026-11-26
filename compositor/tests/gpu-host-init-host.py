#!/usr/bin/env python3
"""Host test: gpu_host.c's init path on surfaceless EGL with no DRM node (what the console has).

Builds src/gpu_host.c (unmodified) + tests/gpu-host-init-host.c against the stock virglrenderer host install of
deps/virglrenderer/build.sh host (build/stock-venus), runs it with Mesa's software EGL, and requires virgl_renderer_init success
and a non-empty VIRGL2 capset.

Usage: gpu-host-init-host.py [--mutant NAME]   (exit 0 = pass; with --mutant, exit 0 = the mutant was killed, i.e. the test failed)
  no_egl_flag      gpu_host.c compiled without VIRGL_RENDERER_USE_EGL in its virgl_renderer_init flags
  platforms_none   linked against a virglrenderer built with -Dplatforms=[] (build/stock-venus-noplat, deps/virglrenderer/build.sh
                   host --platforms=[] --name=stock-venus-noplat; built on demand): vrend has no EGL winsys
"""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / 'compositor/src'


def sh(cmd, **kw):
    return subprocess.run(cmd, text=True, capture_output=True, **kw)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--mutant', choices=['no_egl_flag', 'platforms_none'])
    args = ap.parse_args()
    name = 'stock-venus-noplat' if args.mutant == 'platforms_none' else 'stock-venus'
    prefix = ROOT / 'build' / name / 'install'
    if args.mutant == 'platforms_none' and not (prefix / 'lib/libvirglrenderer.a').is_file():
        r = sh([str(ROOT / 'deps/virglrenderer/build.sh'), 'host', '--platforms=[]', f'--name={name}'])
        if r.returncode:
            sys.exit('mutant virglrenderer build failed:\n' + r.stdout[-2000:] + r.stderr[-2000:])
    if not (prefix / 'lib/libvirglrenderer.a').is_file():
        sys.exit(f'{prefix} missing: run deps/virglrenderer/build.sh host')
    env = dict(os.environ, PKG_CONFIG_PATH=str(prefix / 'lib/pkgconfig'), LIBGL_ALWAYS_SOFTWARE='1')
    pc = sh(['pkg-config', '--static', '--cflags', '--libs', 'virglrenderer-embed'], env=env)
    if pc.returncode:
        sys.exit('pkg-config virglrenderer-embed: ' + pc.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        gpu_host = SRC / 'gpu_host.c'
        source = gpu_host.read_text()
        if args.mutant == 'no_egl_flag':
            assert 'VIRGL_RENDERER_USE_EGL | ' in source
            source = source.replace('VIRGL_RENDERER_USE_EGL | ', '', 1)
        mutated = Path(tmp) / 'gpu_host.c'
        mutated.write_text(source)
        exe = Path(tmp) / 'gpu-host-init-host'
        cc = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-I' + str(SRC), str(mutated), str(SRC / 'gpu_image.c'),
              str(SRC / 'ram_window.c'), str(ROOT / 'compositor/tests/gpu-host-init-host.c'), *pc.stdout.split(),
              '-pthread', '-lvulkan', '-o', str(exe)]
        build = sh(cc, cwd=ROOT / 'compositor/tests')
        if build.returncode:
            sys.exit('build failed:\n' + build.stderr[-3000:])
        run = sh([str(exe)], env=env, timeout=120)
    sys.stdout.write(run.stdout)
    sys.stderr.write(run.stderr[-1500:])
    if run.returncode == 77:
        sys.exit('precondition not met (a DRM render node exists)')
    if args.mutant:
        if run.returncode == 0:
            sys.exit(f'MUTANT SURVIVED: {args.mutant}')
        print(f'mutant {args.mutant} killed (exit {run.returncode})')
        return
    sys.exit(run.returncode)


if __name__ == '__main__':
    main()
