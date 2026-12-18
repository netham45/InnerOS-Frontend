#!/usr/bin/env python3
"""Patches 0111/0112 host test: the GFX10.3 level tests in src/amd, counted per file, against the audited list.

The console is described to Mesa as GFX10.3 while its silicon is GC 10.1.3 (Navi10 plus ray tracing). Every `GFX10_3` level test and every `CHIP_NAVI21`..`CHIP_RAPHAEL_MENDOCINO`
family test chooses the GFX10.3 behaviour on the console; each had to be classified (README, "GFX10.3 tests audited"): a feature the model already switches off, a register
0111 guards, an ACO path 0102/0112 gates on is_gfx10_silicon, a conservative value, a path the console never takes, or a test that is the same on GFX10 and GFX10.3.
This test counts the lines with such a test in every file of src/amd (without the unit tests, the amdgpu winsys and the tools) and compares them with
radv-ps5-gfx103-sites.json, so a Mesa update that adds a test (or a patch that removes one) fails here until the new site is classified and the list is regenerated:
    python3 deps/mesa/tests/radv-ps5-gfx103-sites.py [--src build/mesa/sources/mesa-26.2.0] [--write]
"""
import argparse
import json
import re
import sys
from pathlib import Path

PATTERN = re.compile(r'\bGFX10_3\b|\bCHIP_(?:NAVI2[1-4]|VANGOGH|REMBRANDT|RAPHAEL_MENDOCINO)\b')
SKIP = ('/tests/', '/tools/', '/winsys/amdgpu/')
SUFFIXES = ('.c', '.h', '.cpp')


def scan(amd):
    counts = {}
    for path in sorted(amd.rglob('*')):
        rel = '/' + path.relative_to(amd).as_posix()
        if path.suffix not in SUFFIXES or any(s in rel for s in SKIP):
            continue
        n = sum(1 for line in path.read_text(errors='replace').split('\n') if PATTERN.search(line))
        if n:
            counts[rel[1:]] = n
    return counts


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--src', default='build/mesa/sources/mesa-26.2.0')
    ap.add_argument('--write', action='store_true', help='regenerate the list')
    args = ap.parse_args()
    amd = Path(args.src) / 'src/amd'
    listing = Path(__file__).with_suffix('.json')
    counts = scan(amd)
    if args.write:
        listing.write_text(json.dumps(counts, indent=1, sort_keys=True) + '\n')
        print('wrote', listing, sum(counts.values()), 'lines in', len(counts), 'files')
        return 0
    known = json.loads(listing.read_text())
    failures = 0
    for f in sorted(set(counts) | set(known)):
        if counts.get(f, 0) != known.get(f, 0):
            failures += 1
            print('FAIL %s: %d GFX10.3 level/family tests, the audited list has %d' % (f, counts.get(f, 0), known.get(f, 0)))
    # the guards the audit added must be in place
    cmd = (amd / 'vulkan/radv_cmd_buffer.c').read_text()
    isel = (amd / 'compiler/instruction_selection/aco_select_nir_intrinsics.cpp').read_text()
    for what, ok in (('0111: the FSR state follows has_vrs', cmd.count('!pdev->info.has_vrs') >= 2),
                     ('0112: SHADER_CYCLES needs !is_gfx10_silicon',
                      re.search(r'SCOPE_SUBGROUP && ctx->options->gfx_level >= GFX10_3 &&\s*!bld\.program->dev\.is_gfx10_silicon\)', isel) is not None)):
        if not ok:
            failures += 1
            print('FAIL', what)
    print('radv-ps5-gfx103-sites: %s' % ('FAILED %d' % failures if failures else 'ok (%d lines in %d files)' % (sum(counts.values()), len(counts))))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
