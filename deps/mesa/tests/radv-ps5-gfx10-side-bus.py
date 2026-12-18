#!/usr/bin/env python3
"""Patch 0104 host test: VS_OUT_MISC_SIDE_BUS_ENA with several position exports follows the console's silicon (GFX10), not the GFX10.3 level.

Checks on the patched radv_shader.c that both PA_CL_VS_OUT_CNTL builders (legacy VS, NGG) ask radv_gfx10_3_pos_side_bus(), that no raw
`gfx_level >= GFX10_3 && num_pos_exports` test is left, and compiles the helper's rule against a stub for native GFX10, native GFX10.3, GFX11 and the console
(GFX10.3 level, is_gfx10_silicon set). Run after the full ordered Mesa prepare:
    python3 deps/mesa/tests/radv-ps5-gfx10-side-bus.py [--src build/mesa/sources/mesa-26.2.0] [--cc cc]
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


HARNESS = r'''
#include <stdbool.h>
#include <stdio.h>
enum amd_gfx_level { GFX10 = 4, GFX10_3, GFX11 };
struct compiler_info_t { bool is_gfx10_silicon; };
struct info_t { enum amd_gfx_level gfx_level; struct compiler_info_t compiler_info; };
struct radv_physical_device { struct info_t info; };
@HELPER@
static void show(const char *name, enum amd_gfx_level l, bool silicon, unsigned pos, bool misc)
{
   struct radv_physical_device d = {{l, {silicon}}};
   printf("%s pos=%u misc=%d side=%d\n", name, pos, misc, (int)(misc || (radv_gfx10_3_pos_side_bus(&d) && pos > 1)));
}
int main(void)
{
   show("gfx10", GFX10, true, 2, false);
   show("gfx103", GFX10_3, false, 2, false);
   show("ps5", GFX10_3, true, 2, false);
   show("ps5", GFX10_3, true, 2, true);
   show("ps5", GFX10_3, true, 1, false);
   show("gfx11", GFX11, false, 2, false);
   return 0;
}
'''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--src', default='build/mesa/sources/mesa-26.2.0')
    ap.add_argument('--cc', default='cc')
    args = ap.parse_args()
    text = (Path(args.src) / 'src/amd/vulkan/radv_shader.c').read_text()

    check(text.count('S_02881C_VS_OUT_MISC_SIDE_BUS_ENA(misc_vec_ena || (radv_gfx10_3_pos_side_bus(pdev) && num_pos_exports > 1))') == 2,
          'both PA_CL_VS_OUT_CNTL builders use the silicon-aware rule')
    check(re.search(r'gfx_level >= GFX10_3 && num_pos_exports', text) is None, 'no raw GFX10.3 level test on the position export count is left')
    m = re.search(r'static bool\nradv_gfx10_3_pos_side_bus\(const struct radv_physical_device \*pdev\)\n\{.*?\n\}\n', text, re.S)
    check(m is not None, 'helper found')
    if m is not None:
        check('pdev->info.gfx_level >= GFX10_3 && !pdev->info.compiler_info.is_gfx10_silicon' in m.group(0), 'the helper is the GFX10.3 rule minus the silicon')
        with tempfile.TemporaryDirectory(prefix='sidebus-') as tmp:
            src = Path(tmp) / 't.c'
            exe = Path(tmp) / 't'
            src.write_text(HARNESS.replace('@HELPER@', m.group(0)))
            subprocess.run([args.cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', str(src), '-o', str(exe)], check=True, timeout=120)
            out = subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=30).stdout.splitlines()
        for line in ('gfx10 pos=2 misc=0 side=0', 'gfx103 pos=2 misc=0 side=1', 'ps5 pos=2 misc=0 side=0', 'ps5 pos=2 misc=1 side=1',
                     'ps5 pos=1 misc=0 side=0', 'gfx11 pos=2 misc=0 side=1'):
            check(line in out, 'rule: %s (got %s)' % (line, out))

    print('radv-ps5-gfx10-side-bus: %s' % ('FAILED %d' % failures if failures else 'ok'))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
