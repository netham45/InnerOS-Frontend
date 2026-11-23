#!/usr/bin/env python3
"""Host test for deps/mesa/patches/0018 (a refused shader-arena BO must fail the pipeline, not crash the process).
Compiles the patched radv_pipeline_cache.c with the PS5 build's own include paths (host gcc, -c only) and links radv-shader-oom.c's stubs; the
test injects 'no shader' and expects radv_shader_create() to return NULL. Mutant: the same file with the NULL check removed must crash.
usage: radv-shader-oom.py   (after env/run deps/mesa/build.sh ps5, which leaves build/mesa/ps5/compile_commands.json and the patched sources)
"""
import json, shlex, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
BUILD = ROOT / 'build/mesa/ps5'
SRC = ROOT / 'build/mesa/sources/mesa-26.2.0/src/amd/vulkan/radv_pipeline_cache.c'


def flags():
    for e in json.load(open(BUILD / 'compile_commands.json')):
        if e['file'].endswith('radv_pipeline_cache.c'):
            out, skip = [], False
            for a in shlex.split(e['command'])[1:]:
                if skip:
                    skip = False
                    continue
                if a in ('-o', '-MF', '-MQ', '-MT'):
                    skip = True
                    continue
                if a.startswith(('-MD', '--target', '-target', '--sysroot', '-fcolor', '-Werror', '-Q', '-Wgnu', '-Wno-error', '-Wcomment')) or a == '-c' or a.endswith('radv_pipeline_cache.c'):
                    continue
                out.append(a)
            return out, e['directory']
    raise SystemExit('radv_pipeline_cache.c not in compile_commands.json')


def run(source, tmp, label):
    fl, cwd = flags()
    obj = tmp / (label + '.o')
    exe = tmp / label
    subprocess.run(['gcc', '-w', '-c', '-O1', '-fno-stack-protector'] + fl + [str(source), '-o', str(obj)], cwd=cwd, check=True)
    subprocess.run(['gcc', '-w', '-O1', str(Path(__file__).with_name('radv-shader-oom.c')), str(obj), '-o', str(exe)], check=True)
    r = subprocess.run([str(exe)], capture_output=True, text=True)
    print('%-8s rc=%d %s' % (label, r.returncode, r.stdout.strip()))
    return r.returncode


def main():
    with tempfile.TemporaryDirectory(prefix='radv-oom-', dir=ROOT / 'build') as t:
        tmp = Path(t)
        if run(SRC, tmp, 'patched') != 0:
            raise SystemExit('FAIL: the patched radv_shader_create does not survive a refused shader allocation')
        text = SRC.read_text()
        marker = '      if (!shader)\n         return NULL;\n'
        if marker not in text:
            raise SystemExit('FAIL: the 0018 NULL check is not in the source')
        mutant = tmp / 'radv_pipeline_cache.c'
        mutant.write_text(text.replace(marker, '', 1))
        # the mutant keeps the original include-relative layout: compile it from a copy placed beside the real sources
        beside = SRC.with_name('radv_pipeline_cache_mutant.c')
        beside.write_text(mutant.read_text())
        try:
            rc = run(beside, tmp, 'mutant')
        finally:
            beside.unlink()
        if rc == 0:
            raise SystemExit('FAIL: the mutant without the NULL check survived (the test does not detect the R28 crash)')
        print('OK: patched passes, the pre-fix code crashes (rc=%d)' % rc)


main()
