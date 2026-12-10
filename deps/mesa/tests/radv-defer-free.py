#!/usr/bin/env python3
"""Patch 0060 HOST-MODEL RADV lifetime regression test.

Build a private Mesa source tree patched through 0060 before running this test.
The PS5 winsys requires LLVM/poly even on Linux. From the frontend root:
    cp deps/mesa/ps5_syncfd.{c,h} build/pmem/scratch/mesa-src/src/amd/vulkan/winsys/ps5/
    env/run python3 deps/mesa/tests/radv-defer-free.py \
      --src build/pmem/scratch/mesa-src --install-host-probes
    env/run env \
      PATH="$PWD/build/pmem/mesa-host-model/src/compiler/clc:$PWD/build/pmem/mesa-host-model/src/compiler/spirv:$PATH" \
      PKG_CONFIG_PATH="$PWD/build/host/sysroot/lib/pkgconfig" \
      meson setup build/pmem/scratch/mesa-host-model build/pmem/scratch/mesa-src \
      -Dvulkan-drivers=amd -Dradv-winsys=ps5 -Dllvm=enabled -Dmesa-clc=system \
      -Dgallium-drivers= -Dplatforms= -Dglx=disabled -Degl=disabled \
      -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled \
      -Dbuild-tests=false -Dvulkan-layers= -Dvideo-codecs= \
      -Dshader-cache=disabled -Dzstd=disabled -Dexpat=disabled \
      -Dxmlconfig=disabled -Dvalgrind=disabled -Dlibunwind=disabled \
      --buildtype=debugoptimized
    env/run ninja -C build/pmem/scratch/mesa-host-model src/amd/vulkan/libvulkan_radeon.so
    env/run python3 deps/mesa/tests/radv-defer-free.py \
      --src build/pmem/scratch/mesa-src --build build/pmem/scratch/mesa-host-model

The C driver verifies real VM mappings, deferred-list membership, scratch
ring BO IDs and sizes, and the marker. RADV_DEBUG verifies both shaders'
scratch bytes per invocation. TF invalidation is checked against source.
Host-only probes assert that platform memory frees run without submit_lock.
They live in the private build, not the shipped patch.
"""
import argparse
import json
import os
import re
from pathlib import Path
import shutil
import shlex
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
BASE = 'src/amd/vulkan/winsys/ps5/'
BO = BASE + 'radv_ps5_bo.c'
QUEUE = BASE + 'radv_ps5_winsys.c'
CS = BASE + 'radv_ps5_cs.c'
SYNC = BASE + 'radv_ps5_sync.c'
RADV_QUEUE = 'src/amd/vulkan/radv_queue.c'
PLATFORM = BASE + 'radv_ps5_platform.c'


def replace_once(text, old, new):
    if text.count(old) != 1:
        raise RuntimeError('expected exactly one occurrence of %r, found %d' % (old, text.count(old)))
    return text.replace(old, new, 1)

def install_host_probes(src):
    """Keep observation hooks in the private host-model source, not patch 0060."""
    source = src / QUEUE
    text = source.read_text()
    if 'ps5wl_host_deferred_count(void)' not in text:
        hooks = '''
/* Host-model observation hooks: never part of the shipped PS5 patch. */
__attribute__((visibility("default"))) unsigned ps5wl_host_deferred_count(void);
unsigned
ps5wl_host_deferred_count(void)
{
   struct radv_ps5_queue *queue = radv_ps5_queue_get();
   if (!queue)
      return 0;
   simple_mtx_lock(&queue->deferred_lock);
   unsigned count = queue->deferred_count;
   simple_mtx_unlock(&queue->deferred_lock);
   return count;
}

__attribute__((visibility("default"))) void ps5wl_host_poll(void);
void
ps5wl_host_poll(void)
{
   struct radv_ps5_queue *queue = radv_ps5_queue_get();
   if (queue)
      radv_ps5_queue_reap_bos(queue);
}
'''
        text = replace_once(text, '\nvoid\nradv_ps5_queue_mark_lost', hooks + '\nvoid\nradv_ps5_queue_mark_lost')
    for old_call in ('radv_ps5_queue_poll(queue);', 'radv_ps5_queue_drain(queue, false);'):
        old_poll = 'if (queue)\n      ' + old_call + '\n}'
        if old_poll in text:
            text = replace_once(text, old_poll,
                                'if (queue)\n      radv_ps5_queue_reap_bos(queue);\n}')
    if 'ps5wl_host_free_checks(void)' not in text:
        hooks = '''
/* Private host-model lock assertion and deferred-list identity probe. */
static unsigned host_free_checks;
unsigned ps5wl_host_free_checks(void);
void ps5wl_host_assert_free_unlocked(void);
bool ps5wl_host_deferred_contains(uint64_t id);
__attribute__((visibility("default"))) unsigned
ps5wl_host_free_checks(void)
{
   return p_atomic_read(&host_free_checks);
}
void
ps5wl_host_assert_free_unlocked(void)
{
   struct radv_ps5_queue *queue = radv_ps5_queue_instance;
   if (queue) {
      /* Only the marker spinner runs concurrently in this host model. */
      assert(p_atomic_read(&queue->submit_lock.val) == 0);
      p_atomic_inc(&host_free_checks);
   }
}
__attribute__((visibility("default"))) bool
ps5wl_host_deferred_contains(uint64_t id)
{
   struct radv_ps5_queue *queue = radv_ps5_queue_get();
   if (!queue)
      return false;
   bool found = false;
   simple_mtx_lock(&queue->deferred_lock);
   for (struct radv_ps5_bo *bo = queue->deferred_first; bo; bo = bo->retire_next)
      if (bo->base.obj_id == id)
         found = true;
   simple_mtx_unlock(&queue->deferred_lock);
   return found;
}
'''
        text = replace_once(text, '\nvoid\nradv_ps5_queue_mark_lost', hooks + '\nvoid\nradv_ps5_queue_mark_lost')
    if 'unsigned ps5wl_host_free_checks(void);' not in text:
        text = replace_once(text, 'static unsigned host_free_checks;',
                            'unsigned ps5wl_host_free_checks(void);\n'
                            'void ps5wl_host_assert_free_unlocked(void);\n'
                            'bool ps5wl_host_deferred_contains(uint64_t id);\n'
                            'static unsigned host_free_checks;')
    source.write_text(text)
    source = src / PLATFORM
    text = source.read_text()
    if 'ps5wl_host_assert_free_unlocked' not in text:
        needle = 'radv_ps5_memory_free(struct radv_ps5_memory *memory)\n{\n'
        start = text.rfind(needle)
        if start < 0:
            raise RuntimeError('host-model memory_free not found')
        start += len(needle)
        text = (text[:start] + '   extern void ps5wl_host_assert_free_unlocked(void);\n'
                '   if (memory->cpu)\n      ps5wl_host_assert_free_unlocked();\n' + text[start:])
        source.write_text(text)
    source = src / 'src/vulkan/vulkan.sym'
    text = source.read_text()
    if 'ps5wl_host_free_checks;' not in text:
        text = replace_once(text, '\tlocal:',
                            '\tps5wl_host_deferred_count;\n'
                            '\tps5wl_host_poll;\n'
                            '\tps5wl_host_free_checks;\n'
                            '\tps5wl_host_deferred_contains;\n'
                            '\tlocal:')
        source.write_text(text)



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
    ('reap under submit_lock', SYNC,
     '         radv_ps5_queue_reap_bos(queue);',
     '         simple_mtx_lock(&queue->submit_lock);\n'
     '         radv_ps5_queue_reap_bos(queue);\n'
     '         simple_mtx_unlock(&queue->submit_lock);'),
]


def run(cmd, cwd=None, env=None):
    return subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--src', type=Path, default=ROOT / 'build/pmem/mesa-src')
    parser.add_argument('--build', type=Path, default=ROOT / 'build/pmem/mesa-host-model')
    parser.add_argument('--no-mutants', action='store_true')
    parser.add_argument('--scratch-mutant-only', action='store_true')
    parser.add_argument('--install-host-probes', action='store_true')
    args = parser.parse_args()
    args.src = args.src.resolve()
    args.build = args.build.resolve()
    if os.environ.get('PS5WL_BUILD_ENV') != '1':
        sys.exit('run via env/run (host-model driver requires container libc)')
    if args.install_host_probes:
        install_host_probes(args.src)
        return
    icd = args.build / 'src/amd/vulkan/libvulkan_radeon.so'
    if not icd.exists():
        sys.exit('missing host-model driver: %s' % icd)
    install_host_probes(args.src)
    files = {p: (args.src / p).read_text() for p in (BO, QUEUE, CS, SYNC, RADV_QUEUE)}
    test = args.build / 'radv-defer-free'
    commands = json.loads((args.build / 'compile_commands.json').read_text())
    queue_compile = next(entry for entry in commands
                         if Path(entry['file']).name == 'radv_queue.c')
    mesa_flags = [flag for flag in shlex.split(queue_compile['command'])
                  if flag.startswith(('-I', '-D'))]
    compile_result = run(['cc', '-O1', '-Wall', '-Wextra', *mesa_flags,
                          str(HERE / 'radv-defer-free.c'), '-o', str(test), '-ldl', '-lpthread'],
                         cwd=args.build)
    if compile_result.returncode:
        sys.exit('compile failed:\n' + compile_result.stderr)
    shaders = []
    for size in (256, 1024):
        glsl = args.build / ('radv-scratch-%d.comp' % size)
        spirv = glsl.with_suffix('.spv')
        glsl.write_text('''#version 450
layout(local_size_x=64) in;
layout(set=0,binding=0) buffer Output { uint data[]; };
void main() {
    uint values[%d];
    for (uint i = 0; i < %d; i++)
        values[i] = data[i] ^ gl_LocalInvocationID.x;
    data[0] = values[data[0] %% %d];
}
''' % (size, size, size))
        compiled = run(['glslangValidator', '-V', '-S', 'comp', '-o', str(spirv), str(glsl)])
        if compiled.returncode:
            sys.exit('shader compile failed:\\n' + compiled.stdout + compiled.stderr)
        shaders.append(str(spirv))
    if not source_check(files):
        sys.exit('patched source failed')
    result = run([str(test), str(icd), *shaders],
                 env={**os.environ, 'RADV_DEBUG': 'shaders'})
    scratch = [int(match.group(1)) for line in result.stderr.splitlines()
               if (match := re.fullmatch(r'scratch: ([0-9]+)', line.strip()))]
    print(result.stdout, end='')
    if len(scratch) == 2:
        print('shader scratch bytes/invocation: A=%d B=%d' % tuple(scratch))
    print('patched rc=%d' % result.returncode)
    if result.returncode or len(scratch) != 2 or not (0 < scratch[0] < scratch[1]):
        sys.exit('patched driver or shader scratch statistics failed:\n' + result.stderr)
    if args.no_mutants:
        return
    patched_copy = args.build / 'radv-defer-patched.so'
    shutil.copyfile(icd, patched_copy)
    survivors = []
    executed = 0
    try:
        for name, path, old, new in MUTANTS:
            if args.scratch_mutant_only and name != 'direct free':
                continue
            executed += 1
            source = args.src / path
            source.write_text(replace_once(files[path], old, new))
            if name == 'lost ignored':
                source.write_text(replace_once(
                    source.read_text(),
                    '      if (__atomic_load_n(&queue->lost, __ATOMIC_ACQUIRE))\n         break;',
                    '      /* Ignore queue loss during the detached release. */'))
            try:
                if name == 'TF cache clear removed':
                    if source_check({**files, path: source.read_text()}):
                        sys.exit('TF-cache mutant survived source invariant')
                    print('mutant %-24s killed: source invariant' % name)
                    continue
                built = run(['ninja', '-C', str(args.build), 'src/amd/vulkan/libvulkan_radeon.so'])
                if built.returncode:
                    sys.exit('mutant %s build failure:\n%s' % (name, built.stdout + built.stderr))
                copied = args.build / 'radv-defer-mutant.so'
                shutil.copyfile(icd, copied)
            finally:
                source.write_text(files[path])
            outcome = run([str(test), str(copied), *shaders,
                           *(['--scratch-only'] if name == 'direct free' else [])])
            output = outcome.stdout + outcome.stderr
            failed = [line for line in output.splitlines() if 'FAIL' in line]
            scratch_killed = 'unmapped before marker retirement' in output
            killed = outcome.returncode != 0 and (name != 'direct free' or scratch_killed)
            print('mutant %-24s %s' % (name, 'killed: ' + (failed[0] if failed else 'rc=%d' % outcome.returncode)
                                              if killed else 'SURVIVED'))
            if name == 'direct free':
                print('\n'.join(line for line in output.splitlines() if 'scratch BO ' in line))
            if not killed:
                survivors.append(name)
    finally:
        rebuilt = run(['ninja', '-C', str(args.build), 'src/amd/vulkan/libvulkan_radeon.so'])
        if rebuilt.returncode:
            shutil.copyfile(patched_copy, icd)
        patched_copy.unlink()
        if rebuilt.returncode:
            sys.exit('restore build failed:\n' + rebuilt.stdout + rebuilt.stderr)
    if survivors:
        sys.exit('mutants survived: ' + ', '.join(survivors))
    print('PASS: patched driver and %d mutants' % executed)


if __name__ == '__main__':
    main()
