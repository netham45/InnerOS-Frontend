#!/usr/bin/env python3
"""Host test of the command-stream chunks of the RADV PS5 winsys (radv_ps5_cs.c): small first chunks, no doubling on a split, a reset
that gives a grown stream's buffer back, one spare list per device capped at 16 MiB (patch 0200), and chunks of 64 KiB or more from the
GPU server's arena on its Venus devices (patch 0204).

  deps/mesa/tests/radv-cs-chunks.py [--mesa SRC]      SRC: a Mesa tree with the patch stack applied (default build/mesa/sources/mesa-26.2.0)

Cuts the chunk code out of SRC/src/amd/vulkan/winsys/ps5/radv_ps5_cs.c and the stream's structures out of radv_ps5_winsys.h (the real
text of the patched driver), compiles them with radv-cs-chunks.c (gcc, AddressSanitizer), runs it, then runs the mutants, each of which
must fail: the 80 KiB first chunk, a split that doubles, a reset that keeps the grown buffer, no cap on the spares, a small stream that
takes a big spare, big chunks from the heap (before 0204), an arena chunk given back to the heap, the server's Zink taking arena chunks.
The cut is compiled with __PROSPERO__ (the arena path); the arena is mocked. Exit status 0: the test passed and every mutant was killed."""
import argparse
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
HERE = Path(__file__).resolve().parent

CS_START = '#define RADV_PS5_CS_INITIAL_DW'
CS_END = 'static void\nradv_ps5_cs_execute_ib('
STRUCT_START = 'struct radv_ps5_cs_chunk {'
STRUCT_END = "/* RADV's queues per IP type"

MUTANTS = [
    ('first chunk of 80 KiB', '#define RADV_PS5_CS_INITIAL_DW 2048u', '#define RADV_PS5_CS_INITIAL_DW (20u * 1024)'),
    ('a split doubles the chunk', 'radv_ps5_cs_next_chunk(cs, cs->base.max_dw);', 'radv_ps5_cs_grow(&cs->base, 0);'),
    ('a reset keeps the grown buffer', 'if (cs->base.max_dw > RADV_PS5_CS_INITIAL_DW) {', 'if (0) {'),
    ('no cap on the spares', 'if (ws->cs_spare_bytes + bytes <= RADV_PS5_CS_SPARE_BYTES) {', 'if (1) {'),
    ('a small stream takes a big spare', ' && spare->max_dw / 4 <= *max_dw', ''),
    ('big chunks from the heap (before 0204)',
     '*arena = ws->arena && __atomic_load_n(&ws->venus, __ATOMIC_ACQUIRE) && bytes >= RADV_PS5_CS_ARENA_MIN_BYTES;', '*arena = false;'),
    ('an arena chunk given back to the heap', 'radv_ps5_cs_words_free(spare->words, spare->max_dw, spare->arena);',
     'radv_ps5_cs_words_free(spare->words, spare->max_dw, false);'),
    ("the server's Zink takes arena chunks", ' && __atomic_load_n(&ws->venus, __ATOMIC_ACQUIRE)', ''),
]


def cut(text, start, end, what):
    if start not in text or end not in text:
        sys.exit(f'{what}: the text the test cuts at is not in the source (the test is stale)')
    a = text.index(start)
    return text[a:text.index(end, a)]


def build_and_run(work, cs, structs, name):
    d = work / name
    d.mkdir()
    (d / 'cs.inc').write_text(cs)
    (d / 'structs.inc').write_text(structs)
    exe = d / 'test'
    cc = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-function', '-Wno-unused-parameter', '-pthread',
          '-fsanitize=address,undefined', '-D__PROSPERO__', f'-DCS_CUT="{d / "cs.inc"}"', f'-DSTRUCT_CUT="{d / "structs.inc"}"', '-o', str(exe),
          str(HERE / 'radv-cs-chunks.c')]
    built = subprocess.run(cc, capture_output=True, text=True)
    if built.returncode:
        return 'compile', built.stderr
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=300)
    return ('ok' if run.returncode == 0 else 'fail'), run.stdout + run.stderr


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--mesa', default=str(ROOT / 'build/mesa/sources/mesa-26.2.0'))
    a = p.parse_args()
    winsys = Path(a.mesa) / 'src/amd/vulkan/winsys/ps5'
    cs = cut((winsys / 'radv_ps5_cs.c').read_text(), CS_START, CS_END, 'radv_ps5_cs.c')
    structs = cut((winsys / 'radv_ps5_winsys.h').read_text(), STRUCT_START, STRUCT_END, 'radv_ps5_winsys.h')
    work = Path(tempfile.mkdtemp(prefix='radv-cs-chunks-'))
    try:
        status, out = build_and_run(work, cs, structs, 'real')
        print(out, end='')
        if status != 'ok':
            print(f'FAIL: the real code: {status}')
            return 1
        survived = []
        for i, (name, old, new) in enumerate(MUTANTS):
            if old not in cs:
                sys.exit(f'mutant "{name}": the text it changes is not in the source (the mutant is stale)')
            status, text = build_and_run(work, cs.replace(old, new, 1), structs, f'mutant{i}')
            first = next((line for line in text.splitlines() if line.startswith('FAIL')), status)
            print(f'mutant "{name}": {"KILLED" if status != "ok" else "SURVIVED"} ({first})')
            if status == 'ok':
                survived.append(name)
        if survived:
            print('FAIL: surviving mutants: ' + ', '.join(survived))
            return 1
        print('radv-cs-chunks.py: the test passed and all mutants were killed')
        return 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == '__main__':
    sys.exit(main())
