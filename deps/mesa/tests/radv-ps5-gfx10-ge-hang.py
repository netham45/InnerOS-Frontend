#!/usr/bin/env python3
"""Patch 0101 host test: the GC 10.1 geometry-engine and SPI hang workarounds follow the console's silicon.

The winsys describes the console as GFX10.3 for ACO and register programming; Mesa keys the GFX10 (Navi10 / GFX1013) hang workarounds on the GFX10 level, so
they were all left out. Checks on the sources that radeon_info has has_gfx10_ge_hang_bugs (gfx_level == GFX10, set with the other bug flags), that the three
places that tested the level (ac_compute_late_alloc twice, GE_CNTL.VERT_GRP_SIZE, the NOT_EOP zero-count draw) use it, that the winsys copies it and the
fully-culled / zero-index / iterate256 / vgt-flush flags from the GFX1013 model and asserts them, and compiles the real ac_compute_late_alloc against stub
types to compare the three GPUs: native GFX10 (unchanged), native GFX10.3 (unchanged) and the console (GFX10.3 level with the flag: CU2 and CU3 out of the
late-alloc mask, LATE_ALLOC_GS capped at 64). Run the full ordered Mesa prepare first (or point --src at a tree holding the patched files), then from the
frontend root:
    python3 deps/mesa/tests/radv-ps5-gfx10-ge-hang.py [--src build/mesa/sources/mesa-26.2.0] [--cc cc]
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


def function_text(text, name):
    m = re.search(r'^(?:void\s+)?%s\(' % re.escape(name), text, re.M)
    if not m:
        return None
    start = text.rindex('\n', 0, m.start()) + 1
    if not text[start:m.start()].strip().startswith(('void', 'static')) and text[start:m.start()].strip():
        start = m.start()
    brace = text.index('{', m.end())
    depth = 0
    for i in range(brace, len(text)):
        depth += text[i] == '{'
        depth -= text[i] == '}'
        if depth == 0:
            return text[start:i + 1]
    return None


HARNESS = r'''
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#define BITFIELD_MASK(b) ((b) == 32 ? 0xffffffffu : ((1u << (b)) - 1u))
#define BITFIELD_BIT(b) (1u << (b))
#define BITFIELD_RANGE(b, c) (BITFIELD_MASK(c) << (b))
#define assert(x) ((void)0)
/* The register fields are generated headers' (sid.h): LATE_ALLOC_GS_GFX10 is 7 bits wide (the GFX10 cap of 64 needs them), the VS limit is wider than any value used here. */
#define G_00B204_SPI_SHADER_LATE_ALLOC_GS_GFX10(x) ((x) & 0x7fu)
#define G_00B11C_LIMIT(x) ((x) & 0xffu)
enum amd_gfx_level { GFX9, GFX10, GFX10_3, GFX11, GFX12 };
enum radeon_family { CHIP_NAVI10, CHIP_NAVI14, CHIP_NAVI21, CHIP_GFX1013 };
struct radeon_info {
   enum amd_gfx_level gfx_level;
   enum radeon_family family;
   unsigned min_good_cu_per_sa;
   bool has_gfx10_ge_hang_bugs;
};
@FUNCTION@
static void show(const char *name, struct radeon_info info)
{
   const bool ngg[3] = {false, true, true}, cull[3] = {false, false, true};
   for (int i = 0; i < 3; i++) {
      unsigned late = 0xdead, mask = 0xdead;
      ac_compute_late_alloc(&info, ngg[i], cull[i], false, &late, &mask);
      printf("%s ngg=%d cull=%d late=%u mask=%x\n", name, ngg[i], cull[i], late, mask);
   }
   unsigned late = 0xdead, mask = 0xdead;
   ac_compute_late_alloc(&info, false, false, true, &late, &mask);
   printf("%s scratch late=%u mask=%x\n", name, late, mask);
}
int main(void)
{
   show("gfx10", (struct radeon_info){GFX10, CHIP_NAVI10, 9, true});
   show("gfx103", (struct radeon_info){GFX10_3, CHIP_NAVI21, 9, false});
   show("ps5", (struct radeon_info){GFX10_3, CHIP_NAVI21, 9, true});
   return 0;
}
'''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--src', default='build/mesa/sources/mesa-26.2.0')
    ap.add_argument('--cc', default='cc')
    args = ap.parse_args()
    amd = Path(args.src) / 'src/amd'
    header = (amd / 'common/ac_gpu_info.h').read_text()
    info_c = (amd / 'common/ac_gpu_info.c').read_text()
    util = (amd / 'common/ac_shader_util.c').read_text()
    cmd = (amd / 'vulkan/radv_cmd_buffer.c').read_text()
    winsys = (amd / 'vulkan/winsys/ps5/radv_ps5_winsys.c').read_text()

    check(re.search(r'^\s*bool has_gfx10_ge_hang_bugs;', header, re.M) is not None, 'radeon_info has has_gfx10_ge_hang_bugs')
    check(re.search(r'info->has_gfx10_ge_hang_bugs = info->gfx_level == GFX10;', info_c) is not None, 'the flag is gfx_level == GFX10 (every other GPU unchanged)')

    late = function_text(util, 'ac_compute_late_alloc')
    check(late is not None, 'ac_compute_late_alloc exists')
    if late is not None:
        check('gfx_level == GFX10' not in late, 'ac_compute_late_alloc no longer tests the level for the GFX10 hazards')
        check(late.count('has_gfx10_ge_hang_bugs') == 2, 'ac_compute_late_alloc uses the flag for the LATE_ALLOC_GS cap and the CU mask')

    check('pdev->info.gfx_level == GFX10 && es_type != MESA_SHADER_TESS_EVAL' not in cmd, 'GE_CNTL.VERT_GRP_SIZE workaround is not level-keyed')
    check('pdev->info.has_gfx10_ge_hang_bugs && es_type != MESA_SHADER_TESS_EVAL && ngg_state->hw_max_esverts != 256' in cmd,
          'GE_CNTL.VERT_GRP_SIZE workaround uses the flag')
    m = re.search(r'if \(pdev->info\.(\w+)\) \{\s*/\* GFX10 has a bug that consecutive draw packets with NOT_EOP', cmd)
    check(m is not None and m.group(1) == 'has_gfx10_ge_hang_bugs', 'the NOT_EOP zero-count draw workaround uses the flag')

    take = function_text(winsys, 'radv_ps5_take_gc_10_1_3_traits')
    check(take is not None, 'radv_ps5_take_gc_10_1_3_traits exists')
    if take is not None:
        for field in ('compiler_info.has_ngg_fully_culled_bug', 'has_zero_index_buffer_bug', 'has_two_planes_iterate256_bug', 'has_vgt_flush_ngg_legacy_bug',
                      'has_gfx10_ge_hang_bugs'):
            check(re.search(r'info->%s = model\.%s;' % (re.escape(field), re.escape(field)), take) is not None, 'the winsys copies %s from the GFX1013 model' % field)
            check(re.search(r'assert\(.*info->%s' % re.escape(field), take, re.S) is not None, 'the winsys asserts %s' % field)

    if late is not None:
        with tempfile.TemporaryDirectory(prefix='late-alloc-') as tmp:
            src = Path(tmp) / 'late.c'
            exe = Path(tmp) / 'late'
            src.write_text(HARNESS.replace('@FUNCTION@', late))
            subprocess.run([args.cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', str(src), '-o', str(exe)], check=True, timeout=120)
            out = subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=30).stdout.splitlines()
        want = [
            # native GFX10 (Navi10): CU2 and CU3 out, GS capped at 64
            'gfx10 ngg=0 cull=0 late=36 mask=fff3', 'gfx10 ngg=1 cull=0 late=36 mask=fff3', 'gfx10 ngg=1 cull=1 late=64 mask=fff3', 'gfx10 scratch late=0 mask=ffff',
            # native GFX10.3: only CU1 out, no cap
            'gfx103 ngg=0 cull=0 late=36 mask=fffd', 'gfx103 ngg=1 cull=0 late=36 mask=fffd', 'gfx103 ngg=1 cull=1 late=90 mask=fffd', 'gfx103 scratch late=0 mask=ffff',
            # the console: GFX10.3 ISA, GFX10 silicon
            'ps5 ngg=0 cull=0 late=36 mask=fff3', 'ps5 ngg=1 cull=0 late=36 mask=fff3', 'ps5 ngg=1 cull=1 late=64 mask=fff3', 'ps5 scratch late=0 mask=ffff',
        ]
        for line in want:
            check(line in out, 'late alloc: %s (got %s)' % (line, [o for o in out if o.split(' ')[0] == line.split(' ')[0] and o.split(' ')[1:2] == line.split(' ')[1:2]]))

    print('radv-ps5-gfx10-ge-hang: %s' % ('FAILED %d' % failures if failures else 'ok'))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
