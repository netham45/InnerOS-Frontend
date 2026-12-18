#!/usr/bin/env python3
"""Patch 0102 host test: the GFX10 silicon's shader hazards and hangs follow the console's silicon (ac_compiler_info::is_gfx10_silicon).

0101 moved the geometry-engine and SPI workarounds RADV keys on the GFX10 level onto the silicon; 0102 does the same for ACO, the NIR export lowering and
the PA_CL_NGG_CNTL vertex reuse depth. Checks on the sources that the flag exists (the struct is 64 bytes now, the key hashes all of it), is gfx_level == GFX10,
reaches ACO's `dev`, that every GFX10 hazard site tests it instead of the level (s_barrier before GS_ALLOC_REQ, the two NOP gates, the 0x3f branch fix and the
chained-branch vscnt, s_inst_prefetch, NSA clauses, the NSA dword limit, BVH NSA, the scratch offset bug), that no `gfx_level == GFX10` test is left in
those files, that the winsys copies and asserts the flag, and compiles ACO's real NSA limit chain against stub types for native GFX10, native GFX10.3 and
the console. Run the full ordered Mesa prepare first (or point --src at a tree holding the patched files), then from the frontend root:
    python3 deps/mesa/tests/radv-ps5-gfx10-silicon.py [--src build/mesa/sources/mesa-26.2.0] [--cc cc]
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
enum amd_gfx_level { GFX6, GFX7, GFX8, GFX9, GFX10, GFX10_3, GFX11, GFX12 };
struct dev_t { bool is_gfx10_silicon; unsigned max_nsa_vgprs; };
struct program_t { enum amd_gfx_level gfx_level; struct dev_t dev; };
static void chain(struct program_t *program)
{
@CHAIN@
}
static void show(const char *name, enum amd_gfx_level l, bool silicon)
{
   struct program_t p = {l, {silicon, 99}};
   chain(&p);
   printf("%s nsa=%u\n", name, p.dev.max_nsa_vgprs);
}
int main(void)
{
   show("gfx10", GFX10, true);
   show("gfx103", GFX10_3, false);
   show("ps5", GFX10_3, true);
   show("gfx11", GFX11, false);
   return 0;
}
'''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--src', default='build/mesa/sources/mesa-26.2.0')
    ap.add_argument('--cc', default='cc')
    args = ap.parse_args()
    amd = Path(args.src) / 'src/amd'

    def text(rel):
        return (amd / rel).read_text()

    header = text('common/ac_gpu_info.h')
    info_c = text('common/ac_gpu_info.c')
    aco_ir = text('compiler/aco_ir.cpp')
    aco_ir_h = text('compiler/aco_ir.h')
    nops = text('compiler/aco_insert_NOPs.cpp')
    clauses = text('compiler/aco_form_hard_clauses.cpp')
    asm_ = text('compiler/aco_assembler.cpp')
    opt = text('compiler/aco_optimizer.cpp')
    sel = text('compiler/instruction_selection/aco_select_nir.cpp')
    intr = text('compiler/instruction_selection/aco_select_nir_intrinsics.cpp')
    export = text('common/nir/ac_nir_prerast_utils.c')
    queue = text('vulkan/radv_queue.c')
    winsys = text('vulkan/winsys/ps5/radv_ps5_winsys.c')

    check(re.search(r'uint32_t is_gfx10_silicon : 1;', header) is not None, 'ac_compiler_info has is_gfx10_silicon')
    check('STATIC_ASSERT(sizeof(struct ac_compiler_info) == 64);' in info_c, 'the compiler info is 64 bytes (the cache key hashes it whole)')
    check('out->is_gfx10_silicon = info->gfx_level == GFX10;' in info_c, 'the flag is gfx_level == GFX10 (every other GPU unchanged)')
    check('bool is_gfx10_silicon = false;' in aco_ir_h, 'ACO dev has is_gfx10_silicon')
    check('program->dev.is_gfx10_silicon = options->compiler_info->is_gfx10_silicon;' in aco_ir, 'ACO takes the flag from the compiler info')

    check(nops.count('if (!state.program->dev.is_gfx10_silicon)\n      return; /* no other hazards/bugs to mitigate */') == 2, 'both NOP hazard gates test the silicon')
    check('program->dev.is_gfx10_silicon && instr->isMIMG()' in clauses, 'NSA image instructions stay out of clauses on the silicon')
    check(asm_.count('ctx.program->dev.is_gfx10_silicon') >= 3, 'the assembler tests the silicon (vscnt for a chained branch, fix_branches_gfx10, prefetch)')
    check('if (ctx.program->dev.is_gfx10_silicon)\n         fix_branches_gfx10(ctx, out);' in asm_, 'fix_branches_gfx10 runs on the silicon')
    check(re.search(r'change_prefetch = ctx\.program->gfx_level >= GFX10_3 && !ctx\.program->dev\.is_gfx10_silicon', asm_) is not None, 's_inst_prefetch is not used on the silicon')
    check('negative_unaligned_scratch_offset_bug = ctx.program->dev.is_gfx10_silicon;' in opt, 'the scratch offset bug follows the silicon')
    check(re.search(r'if \(program->dev\.is_gfx10_silicon && program->stage\.hw == AC_HW_NEXT_GEN_GEOMETRY_SHADER &&\s+!program->stage\.has\(SWStage::GS\)\) \{[^}]*s_barrier',
                    sel, re.S) is not None, 'the s_barrier before GS_ALLOC_REQ follows the silicon')
    check(intr.count('bld.program->dev.is_gfx10_silicon') == 2, 'BVH image instructions take one contiguous vector on the silicon')
    check('gfx_level == GFX10 || gfx_level == GFX10_3 ? AC_EXP_FLAG_VALID_MASK : 0' in export, 'POS0 exports carry the valid mask on GFX10.3 too')
    check('pdev->info.gfx_level >= GFX10_3 && !pdev->info.compiler_info.is_gfx10_silicon ? 30 : 0' in queue, 'PA_CL_NGG_CNTL vertex reuse depth is 0 on the silicon')

    for name, body in (('aco_insert_NOPs.cpp', nops), ('aco_form_hard_clauses.cpp', clauses), ('aco_assembler.cpp', asm_), ('aco_optimizer.cpp', opt),
                       ('aco_select_nir.cpp', sel)):
        check(not re.search(r'gfx_level (==|!=) GFX10\b(?!_)', body), '%s has no gfx_level == GFX10 test left' % name)

    for field in ('compiler_info.is_gfx10_silicon', 'has_htile_stencil_mipmap_bug'):
        check(re.search(r'info->%s = model\.%s;' % (re.escape(field), re.escape(field)), winsys) is not None, 'the winsys copies %s from the GFX1013 model' % field)
        check(re.search(r'assert\(.*info->%s' % re.escape(field), winsys, re.S) is not None, 'the winsys asserts %s' % field)

    m = re.search(r'   if \(program->gfx_level >= GFX12\) \{\n      /\* Same as GFX11, except one less for VSAMPLE\. \*/.*?program->dev\.max_nsa_vgprs = 0;\n   \}', aco_ir, re.S)
    check(m is not None, 'ACO NSA limit chain found')
    if m is not None:
        with tempfile.TemporaryDirectory(prefix='nsa-') as tmp:
            src = Path(tmp) / 'nsa.c'
            exe = Path(tmp) / 'nsa'
            src.write_text(HARNESS.replace('@CHAIN@', m.group(0)))
            subprocess.run([args.cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', str(src), '-o', str(exe)], check=True, timeout=120)
            out = subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=30).stdout.splitlines()
        for line in ('gfx10 nsa=5', 'gfx103 nsa=13', 'ps5 nsa=5', 'gfx11 nsa=4'):
            check(line in out, 'NSA limit: %s (got %s)' % (line, out))

    print('radv-ps5-gfx10-silicon: %s' % ('FAILED %d' % failures if failures else 'ok'))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
