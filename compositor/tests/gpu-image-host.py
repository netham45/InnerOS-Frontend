#!/usr/bin/env python3
"""Host proof of the compositor's half of the zero-copy scanout (compositor/tests/gpu-image-host.c):

  src/gpu_image.c                     the live-image table: a window is unmapped only when the core released it AND every compositor claim was put; a descriptor the host did not make is never claimed
  src/ram_window.c (Linux host branch) the guest's own pages are the window (no copy); runs that cannot be stitched are refused
  src/backend/ps5/zc_desc.h           the descriptor the host builds and the compositor checks before it samples anything

--mutant NAME builds a copy with one deliberate defect; the run must FAIL (exit 0 = killed, 3 = survived):
  acquire_any   the compositor claims an image whatever descriptor the wire names
  free_early    the core's release unmaps the window although the compositor still holds a claim
  window_copy   the RAM window is a malloc'ed copy of the guest's pages
  desc_no_align the descriptor check accepts a window that is not on a 16 KiB group

Usage: compositor/tests/gpu-image-host.py [--mutant NAME]"""
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT.parent / 'build' / 'gpu-image-host'

MUTANTS = {
    'acquire_any': ('src/gpu_image.c', 'image->core_released || memcmp(image->desc, desc, sizeof(image->desc)) != 0', 'image->core_released'),
    'free_early': ('src/gpu_image.c', '    image->core_released = true;\n    struct image *dead = drop(image);',
                   '    image->core_released = true;\n    image->refs = 1;\n    struct image *dead = drop(image);'),
    'window_copy': ('src/ram_window.c', '    *window = runs[0].ptr;                              /* addressable in this process and GPU-importable as it is */\n    *bytes = (size_t)round_group(runs[0].length);',
                    '    *bytes = (size_t)round_group(runs[0].length);\n    *window = aligned_alloc(GROUP, *bytes);\n    memcpy(*window, runs[0].ptr, *bytes);'),
    'desc_no_align': ('src/backend/ps5/zc_desc.h', '    if (!window || (window & 0x3fff) || !extent', '    if (!window || !extent'),
}


def main():
    mutant = sys.argv[sys.argv.index('--mutant') + 1] if '--mutant' in sys.argv else None
    tag = '_' + mutant if mutant else ''
    work = OUT / ('src' + tag)
    work.mkdir(parents=True, exist_ok=True)
    srcs = {}
    for name in ('src/gpu_image.c', 'src/gpu_image.h', 'src/ram_window.c', 'src/ram_window.h', 'src/lkl_gpu_host_ops.h', 'src/backend/ps5/zc_desc.h'):
        dst = work / name
        dst.parent.mkdir(parents=True, exist_ok=True)
        text = (ROOT / name).read_text()
        if mutant and MUTANTS[mutant][0] == name:
            old, new = MUTANTS[mutant][1:]
            if text.count(old) != 1:
                raise SystemExit('mutant %s: pattern not found exactly once in %s' % (mutant, name))
            text = text.replace(old, new)
        dst.write_text(text)
        srcs[name] = dst
    exe = OUT / ('gpu-image-host' + tag)
    cc = ['gcc', '-O1', '-g', '-Wall', '-Wextra', '-pthread', '-std=gnu11', '-I' + str(work / 'src'),
          str(ROOT / 'tests/gpu-image-host.c'), str(srcs['src/gpu_image.c']), str(srcs['src/ram_window.c']), '-o', str(exe)]
    build = subprocess.run(cc, capture_output=True, text=True)
    if build.returncode:
        print(json.dumps({'build_exit': build.returncode, 'stderr': build.stderr[-6000:]}))
        return 1
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    result = {'build_exit': 0, 'exit': run.returncode, 'stdout': run.stdout.strip(), 'stderr': [l for l in run.stderr.splitlines() if l.startswith('FAIL')][:6]}
    print(json.dumps(result))
    if mutant:
        return 0 if run.returncode != 0 else 3
    return 0 if run.returncode == 0 else 1


if __name__ == '__main__':
    sys.exit(main())
