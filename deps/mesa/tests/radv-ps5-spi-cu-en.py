#!/usr/bin/env python3
"""Patch 0107 host test: the console's radeon_info carries spi_cu_en, the mask every CU_EN field is ANDed with.

ac_query_gpu_info ends with set_custom_cu_en_mask(), which sets info->spi_cu_en = ~0 (AMD_CU_MASK narrows it). ac_apply_cu_en ANDs every CU_EN field the driver
programs (the SPI_SHADER_PGM_RSRC3/RSRC4 of each stage, the late-alloc CU masks, COMPUTE_STATIC_THREAD_MGMT_SE*) with it. The console's description never ran that
step, so spi_cu_en was 0 and every CU_EN came out 0, which makes the hardware ignore the non-compute CU masks: GFX10's "CU2 and CU3 out of the late-alloc mask,
to prevent a hw deadlock" (ac_compute_late_alloc) never reached it. Checks on the patched sources that the winsys sets spi_cu_en to all ones, and compiles the real
ac_apply_cu_en against stub types for 0 (the old state: the late-alloc mask is erased, so the model is not vacuous) and for what the winsys sets (the mask arrives
unchanged). Run after the full ordered Mesa prepare:
    python3 deps/mesa/tests/radv-ps5-spi-cu-en.py [--src build/mesa/sources/mesa-26.2.0] [--cc cc]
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
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#define BITFIELD_MASK(b) ((b) == 32 ? 0xffffffffu : ((1u << (b)) - 1))
enum { GFX10 = 12, GFX12 = 16 };
struct radeon_info { int gfx_level; uint32_t spi_cu_en; uint32_t max_good_cu_per_sa; };
@FUNC@
int main(int argc, char **argv)
{
   (void)argc;
   struct radeon_info info = {GFX10, (uint32_t)strtoul(argv[1], 0, 0), 10};
   /* S_00B21C-like RSRC3 word: CU_EN in bits [15:0], WAVE_LIMIT [21:16]; late-alloc mask for GFX10 = all CUs of the SA but CU2 and CU3 */
   const uint32_t clear_mask = 0xffff0000u;
   const uint32_t late_alloc_mask = 0x03f3u;
   const uint32_t value = late_alloc_mask | (0x3fu << 16);
   printf("rsrc3=%x compute=%x\n", ac_apply_cu_en(value, clear_mask, 0, &info), ac_apply_cu_en(0xffffu, 0xffff0000u, 0, &info));
   return 0;
}
'''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--src', default='build/mesa/sources/mesa-26.2.0')
    ap.add_argument('--cc', default='cc')
    args = ap.parse_args()
    amd = Path(args.src) / 'src/amd'
    winsys = (amd / 'vulkan/winsys/ps5/radv_ps5_winsys.c').read_text()
    util = (amd / 'common/ac_shader_util.c').read_text()
    gpu = (amd / 'common/ac_gpu_info.c').read_text()

    check('info->spi_cu_en = ~0u;' in winsys, 'the winsys sets spi_cu_en to all ones')
    check('info->spi_cu_en = ~0;' in gpu, 'ac_gpu_info.c starts spi_cu_en as all ones (set_custom_cu_en_mask)')
    check(re.search(r'info->spi_cu_en = ~0u;\n\s*info->spi_cu_en_has_effect = false;', winsys) is not None, 'and spi_cu_en_has_effect stays false')

    m = re.search(r'uint32_t ac_apply_cu_en\(.*?\n\}\n', util, re.S)
    check(m is not None, 'ac_apply_cu_en found')
    if m is not None:
        with tempfile.TemporaryDirectory(prefix='cuen-') as tmp:
            src = Path(tmp) / 't.c'
            exe = Path(tmp) / 't'
            src.write_text(HARNESS.replace('@FUNC@', m.group(0)))
            subprocess.run([args.cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', str(src), '-o', str(exe)], check=True, timeout=120)
            run = lambda v: subprocess.run([str(exe), v], check=True, capture_output=True, text=True, timeout=30).stdout.strip()
            old = run('0')
            new = run('0xffffffff')
        check(old == 'rsrc3=3f0000 compute=0', 'the old state erases every CU mask (got %s)' % old)
        check(new == 'rsrc3=3f03f3 compute=ffff', 'all ones keeps the late-alloc mask and every CU for compute (got %s)' % new)

    print('radv-ps5-spi-cu-en: %s' % ('FAILED %d' % failures if failures else 'ok'))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
