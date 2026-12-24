#!/usr/bin/env python3
"""Patch 0199 host-model test (with the host-pointer half of 0041): memory RADV imports from a host pointer is retired to its owner only
after the GPU passed it, once, never on a lost queue; it counts in the budget's usage; a screen window imports as host memory.

  deps/mesa/tests/radv-import-retire.py --src SRC --build BUILD [--no-mutants]

SRC: the patched Mesa tree; BUILD: its host-model build (-Dvulkan-drivers=amd -Dradv-winsys=ps5, any other drivers too) with
src/amd/vulkan/libvulkan_radeon.so built. Compiles radv-import-retire.c (the GPU server's hooks, exported), runs it against the driver
(about 15 s: the lost queue is the stall timeout), then rebuilds the driver once per mutant, each of which must fail: an imported buffer
retired at its destroy (the code before 0199), a lost queue that retires, imports left out of the budget, no memory type for a
host-pointer import (pf74's layout). The driver is rebuilt unmutated at the end. Exit status 0: passed and every mutant killed."""
import argparse
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
BO = 'src/amd/vulkan/winsys/ps5/radv_ps5_bo.c'
WINSYS = 'src/amd/vulkan/winsys/ps5/radv_ps5_winsys.c'
MEMORY = 'src/amd/vulkan/radv_device_memory.c'
DEVICE = 'src/amd/vulkan/radv_device.c'

# (name, file, [(old, new), ...])
MUTANTS = [
    ('imported buffer retired at its destroy (before 0199)', BO, [
        ('   if (bo->imported) {\n      radv_ps5_queue_defer_bo(ws->queue, bo);\n      return;\n   }',
         '   if (bo->imported) {\n      if (ps5wl_host_pointer_retired)\n         ps5wl_host_pointer_retired(bo->memory.cpu, bo->memory.bytes);\n'
         '      free(bo);\n      return;\n   }')]),
    ('a lost queue retires', WINSYS, [
        ('while (!__atomic_load_n(&queue->lost, __ATOMIC_ACQUIRE) && queue->deferred_first &&', 'while (queue->deferred_first &&'),
        ('      if (__atomic_load_n(&queue->lost, __ATOMIC_ACQUIRE))\n         break;\n', '')]),
    ('imports left out of the budget', MEMORY, [
        ('mem->user_ptr ? pAllocateInfo->allocationSize : mem->alloc_size', 'mem->alloc_size')]),
    ("no type for a host-pointer import (pf74's unified layout)", DEVICE, [
        ('BITFIELD_MASK(pdev->memory_properties.memoryTypeCount) & ~pdev->memory_types_32bit;', '0;')]),
]


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--src', type=Path, required=True)
    p.add_argument('--build', type=Path, required=True)
    p.add_argument('--no-mutants', action='store_true')
    a = p.parse_args()
    driver = a.build / 'src/amd/vulkan/libvulkan_radeon.so'
    exe = a.build / 'radv-import-retire'
    built = run(['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-rdynamic', f'-I{a.src / "include"}', '-o', str(exe),
                 str(HERE / 'radv-import-retire.c'), '-ldl', '-lpthread'])
    if built.returncode:
        sys.exit('compile failed:\n' + built.stderr)

    def build_driver():
        b = run(['ninja', '-C', str(a.build), 'src/amd/vulkan/libvulkan_radeon.so'])
        if b.returncode:
            sys.exit('driver build failed:\n' + b.stdout[-4000:] + b.stderr[-4000:])

    def test(recovery):
        # Without recovery (patch 0142) a lost queue keeps its deferred list, and only the lost check keeps it from being retired.
        env = {**os.environ, 'PS5WL_RADV_QUEUE_RECOVERY': '1' if recovery else '0'}
        t = run([str(exe), str(driver)], timeout=300, env=env)
        return t.returncode, t.stdout + t.stderr

    build_driver()
    for recovery in (False, True):
        rc, out = test(recovery)
        print(f'--- queue recovery {"on" if recovery else "off"}\n' + out, end='')
        if rc:
            print('FAIL: the patched driver')
            return 1
    if a.no_mutants:
        return 0
    survived = []
    for name, path, edits in MUTANTS:
        source = a.src / path
        text = source.read_text()
        mutated = text
        for old, new in edits:
            if mutated.count(old) != 1:
                sys.exit(f'mutant "{name}": the text it changes is not in {path} once (the mutant is stale)')
            mutated = mutated.replace(old, new, 1)
        source.write_text(mutated)
        try:
            build_driver()
            rc, out = test(False)
        finally:
            source.write_text(text)
        first = next((line for line in out.splitlines() if line.startswith('FAIL')), f'rc={rc}')
        print(f'mutant "{name}": {"KILLED" if rc else "SURVIVED"} ({first})')
        if not rc:
            survived.append(name)
    build_driver()
    if survived:
        print('FAIL: surviving mutants: ' + ', '.join(survived))
        return 1
    print('radv-import-retire.py: the test passed and all mutants were killed')
    return 0


if __name__ == '__main__':
    sys.exit(main())
