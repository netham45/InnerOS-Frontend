#!/usr/bin/env python3
"""Patch 0060 HOST-MODEL RADV lifetime regression test.

Build a private patched Mesa source tree and host driver before running this test.
The PS5 winsys requires LLVM/poly even on Linux. From the frontend root:
    env/run meson setup build/pmem/mesa-host-model build/pmem/mesa-src \
      -Dvulkan-drivers=amd -Dradv-winsys=ps5 -Dllvm=enabled -Dmesa-clc=system \
      -Dgallium-drivers= -Dplatforms= -Dglx=disabled -Degl=disabled \
      -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled \
      -Dbuild-tests=false -Dvulkan-layers= -Dvideo-codecs= \
      -Dshader-cache=disabled -Dzstd=disabled -Dexpat=disabled \
      -Dxmlconfig=disabled -Dvalgrind=disabled -Dlibunwind=disabled \
      --buildtype=debugoptimized
    env/run ninja -C build/pmem/mesa-host-model src/amd/vulkan/libvulkan_radeon.so
    env/run python3 deps/mesa/tests/radv-defer-free.py

The C driver verifies real VM mappings, deferred counts and the marker. TF
invalidation and scratch growth are checked against source. The private build
exports a count-only probe; vkFreeMemory and scratch replacement both call
the same winsys buffer_destroy method.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
BASE = 'src/amd/vulkan/winsys/ps5/'
BO = BASE + 'radv_ps5_bo.c'
QUEUE = BASE + 'radv_ps5_winsys.c'
CS = BASE + 'radv_ps5_cs.c'
RADV_QUEUE = 'src/amd/vulkan/radv_queue.c'


def replace_once(text, old, new):
    if text.count(old) != 1:
        raise RuntimeError('expected exactly one occurrence of %r, found %d' % (old, text.count(old)))
    return text.replace(old, new, 1)


def source_check(files):
    bo, queue, cs = (files[p] for p in (BO, QUEUE, CS))
    radv_queue = files[RADV_QUEUE]
    checks = {
        'direct BO destruction defers': '   radv_ps5_queue_defer_bo(bo->queue, bo);' in bo,
        'deferred count increments': '   queue->deferred_count++;' in queue,
        'BO retire sequence is captured': '   bo->retire_seq = queue->submitted_seq;' in queue,
        'lost queue never reaps': 'while (!__atomic_load_n(&queue->lost, __ATOMIC_ACQUIRE) && queue->deferred_first &&' in queue,
        'reap only completed BOs': 'queue->deferred_first->retire_seq <= completed)' in queue,
        'TF cache cleared for its BO': ('ring_va - base < bo->memory.bytes' in queue and
            '      queue->tess_factor_ring_va = 0;' in queue and
            '      queue->tess_factor_ring_size = 0;' in queue),
        'TF ring is registered again after cache invalidation': 'radv_ps5_set_tess_factor_ring(ctx->tess_factor_ring_va, ctx->tess_factor_ring_size)' in cs,
        'ring growth destroys old winsys BO': ('radv_bo_destroy(device, NULL, queue->compute_scratch_bo)' in radv_queue and
            'radv_ps5_buffer_destroy' in bo),
    }
    for name, ok in checks.items():
        print('source %-53s %s' % (name, 'ok' if ok else 'FAIL'))
    return all(checks.values())


MUTANTS = [
    ('direct free', BO, '   radv_ps5_queue_defer_bo(bo->queue, bo);',
     '   radv_ps5_memory_free(&bo->memory);\n   free(bo);'),
    ('retire_seq missing', QUEUE, '   bo->retire_seq = queue->submitted_seq;', '   bo->retire_seq = 0;'),
    ('lost ignored', QUEUE, 'while (!__atomic_load_n(&queue->lost, __ATOMIC_ACQUIRE) && queue->deferred_first &&',
     'while (queue->deferred_first &&'),
    ('reap wrong comparison', QUEUE, 'queue->deferred_first->retire_seq <= completed)',
     'queue->deferred_first->retire_seq > completed)'),
    ('TF cache clear removed', QUEUE,
     '      queue->tess_factor_ring_va = 0;\n      queue->tess_factor_ring_size = 0;',
     '      /* The stale TF cache survives destruction. */'),
]


def run(cmd):
    return subprocess.run(cmd, capture_output=True, text=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--src', type=Path, default=ROOT / 'build/pmem/mesa-src')
    parser.add_argument('--build', type=Path, default=ROOT / 'build/pmem/mesa-host-model')
    parser.add_argument('--no-mutants', action='store_true')
    args = parser.parse_args()
    if os.environ.get('PS5WL_BUILD_ENV') != '1':
        sys.exit('run via env/run (host-model driver requires container libc)')
    icd = args.build / 'src/amd/vulkan/libvulkan_radeon.so'
    if not icd.exists():
        sys.exit('missing host-model driver: %s' % icd)
    files = {p: (args.src / p).read_text() for p in (BO, QUEUE, CS, RADV_QUEUE)}
    test = ROOT / 'build/pmem/radv-defer-free'
    compile_result = run(['cc', '-O1', '-Wall', '-Wextra', '-I', str(args.src / 'include'),
                          str(HERE / 'radv-defer-free.c'), '-o', str(test), '-ldl', '-lpthread'])
    if compile_result.returncode:
        sys.exit('compile failed:\n' + compile_result.stderr)
    shaders = []
    for size in (16, 1024):
        glsl = ROOT / ('build/pmem/radv-scratch-%d.comp' % size)
        spirv = glsl.with_suffix('.spv')
        glsl.write_text('''#version 450
layout(local_size_x=64) in;
layout(set=0,binding=0) buffer Output { uint value; };
void main() {
    uint values[%d];
    for (uint i = 0; i < %d; i++) values[i] = i + gl_LocalInvocationID.x;
    value = values[value %% %d];
}
''' % (size, size, size))
        compiled = run(['glslangValidator', '-V', '-S', 'comp', '-o', str(spirv), str(glsl)])
        if compiled.returncode:
            sys.exit('shader compile failed:\\n' + compiled.stdout + compiled.stderr)
        shaders.append(str(spirv))
    if not source_check(files):
        sys.exit('patched source failed')
    result = run([str(test), str(icd), *shaders])
    print(result.stdout + result.stderr, end='')
    print('patched rc=%d' % result.returncode)
    if result.returncode:
        sys.exit('patched driver failed')
    if args.no_mutants:
        return
    survivors = []
    try:
        for name, path, old, new in MUTANTS:
            source = args.src / path
            source.write_text(replace_once(files[path], old, new))
            try:
                if name == 'TF cache clear removed':
                    if source_check({**files, path: source.read_text()}):
                        sys.exit('TF-cache mutant survived source invariant')
                    print('mutant %-24s killed: source invariant' % name)
                    continue
                built = run(['ninja', '-C', str(args.build), 'src/amd/vulkan/libvulkan_radeon.so'])
                if built.returncode:
                    sys.exit('mutant %s build failure:\n%s' % (name, built.stdout + built.stderr))
                copied = ROOT / 'build/pmem/radv-defer-mutant.so'
                shutil.copyfile(icd, copied)
            finally:
                source.write_text(files[path])
            outcome = run([str(test), str(copied), *shaders])
            failed = [line for line in (outcome.stdout + outcome.stderr).splitlines() if 'FAIL' in line]
            print('mutant %-24s %s' % (name, 'killed: ' + (failed[0] if failed else 'rc=%d' % outcome.returncode)
                                              if outcome.returncode else 'SURVIVED'))
            if not outcome.returncode:
                survivors.append(name)
    finally:
        for path, original in files.items():
            if (args.src / path).read_text() != original:
                (args.src / path).write_text(original)
        built = run(['ninja', '-C', str(args.build), 'src/amd/vulkan/libvulkan_radeon.so'])
        if built.returncode:
            sys.exit('restore build failed:\n' + built.stdout + built.stderr)
    if survivors:
        sys.exit('mutants survived: ' + ', '.join(survivors))
    print('PASS: patched driver and %d mutants' % len(MUTANTS))


if __name__ == '__main__':
    main()
