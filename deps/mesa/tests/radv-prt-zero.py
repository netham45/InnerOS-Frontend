#!/usr/bin/env python3
"""Patch 0105 host test: the sparse zero block is GPU read-write and every submit scrubs it.

Checks on the patched winsys sources that
  * PRT_ZERO_PROTECTION (radv_ps5_prt.c) grants the GPU read AND write (a read-only block turned a store to a non-resident page into a GCVM
    "Read Only page access" fault that stops the GPU: Borderlands 4, 1585 s),
  * the CPU view of the block is kept for the scrub (no munmap of it after the zeroing),
  * radv_ps5_cs_submit calls ps5_prt_zero_scrub() before it takes the submit lock,
  * nothing still calls the block read-only,
then builds and runs the scrub logic test (radv-prt-zero.c). Run after the full ordered Mesa prepare:
    python3 deps/mesa/tests/radv-prt-zero.py [--src build/mesa/sources/mesa-26.2.0] [--cc cc]
"""
import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

failures = 0


def check(cond, what):
    global failures
    if not cond:
        failures += 1
        print('FAIL', what)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--src', default='build/mesa/sources/mesa-26.2.0')
    ap.add_argument('--cc', default='cc')
    args = ap.parse_args()
    root = Path(__file__).resolve().parents[3]
    ws = (root / args.src / 'src/amd/vulkan/winsys/ps5') if not Path(args.src).is_absolute() else Path(args.src) / 'src/amd/vulkan/winsys/ps5'
    prt = (ws / 'radv_ps5_prt.c').read_text()
    cs = (ws / 'radv_ps5_cs.c').read_text()
    hdr = (ws / 'radv_ps5_platform.h').read_text()

    m = re.search(r'#define PRT_ZERO_PROTECTION \((.*)\)', prt)
    check(m is not None, 'PRT_ZERO_PROTECTION defined')
    if m:
        check('PS5_KERNEL_PROT_GPU_READ' in m.group(1) and 'PS5_KERNEL_PROT_GPU_WRITE' in m.group(1),
              'zero block protection grants GPU read and write: ' + m.group(1))
    check('GPU-read-only' not in prt and 'GPU-read-only' not in hdr, 'no comment still calls the zero block GPU-read-only')

    zero_fn = re.search(r'static bool\nprt_zero_block_locked\(void\)\n\{.*?\n\}\n', prt, re.S)
    check(zero_fn is not None, 'prt_zero_block_locked found')
    if zero_fn:
        body = zero_fn.group(0)
        check('prt_zero_cpu' in body, 'the CPU view of the block is recorded')
        after_store = body.split('prt_zero_cpu', 1)[-1]
        check('sceKernelMunmap' not in after_store and not re.search(r'sceKernelMunmap\(cpu', body.split('memset')[-1]),
              'the CPU view is not unmapped after the zeroing')

    sub = re.search(r'radv_ps5_cs_submit\(.*?\n\}\n', cs, re.S)
    check(sub is not None, 'radv_ps5_cs_submit found')
    if sub:
        body = sub.group(0)
        scrub = body.find('ps5_prt_zero_scrub()')
        lock = body.find('simple_mtx_lock(&queue->submit_lock)')
        check(scrub >= 0, 'cs_submit scrubs the zero block')
        check(0 <= scrub < lock, 'the scrub runs before the submit lock is taken')
    check('void ps5_prt_zero_scrub(void);' in hdr, 'ps5_prt_zero_scrub declared')

    with tempfile.TemporaryDirectory(dir=str(Path.home())) as tmp:
        exe = Path(tmp) / 'radv-prt-zero'
        build = subprocess.run([args.cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-pthread', f'-I{ws}',
                                str(Path(__file__).with_name('radv-prt-zero.c')), '-o', str(exe)], capture_output=True, text=True)
        check(build.returncode == 0, 'radv-prt-zero.c builds: ' + build.stderr[:400])
        if build.returncode == 0:
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            check(run.returncode == 0 and 'ok' in run.stdout, 'radv-prt-zero runs: ' + run.stdout + run.stderr)

    print('FAIL' if failures else 'ok', failures)
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
