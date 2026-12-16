#!/usr/bin/env python3
"""Patch 0090 host test: the PS5 preamble leaves the tessellation ring registers to AGC.

The system owns VGT_TF_RING_SIZE, VGT_TF_MEMORY_BASE and VGT_HS_OFFCHIP_PARAM (sceAgcDriverSetTFRing, kernel 0x7357b1, and
sceAgcDriverSetHsOffchipParam, 0x7355a3, write them by MMIO; the context writes them back only at process start, 0x733e60). A
SET_UCONFIG_REG of ours at the start of every part would leave our ring in the registers for whoever runs next. Checks on the
sources that radv_emit_tess_factor_ring emits nothing when the winsys takes the ring itself (ctx_set_tess_factor_ring), that the
PS5 winsys provides that hook, and that the winsys still hands the ring and the off-chip size to AGC. Run the full ordered Mesa
prepare first, then from the frontend root:
    python3 deps/mesa/tests/radv-ps5-tess-regs.py [--src build/mesa/sources/mesa-26.2.0]
"""
import argparse
import re
import sys
from pathlib import Path

failures = 0


def check(cond, what):
    global failures
    if not cond:
        failures += 1
        print('FAIL', what)


def function_body(text, name):
    m = re.search(r'^%s\(' % re.escape(name), text, re.M)
    if not m:
        return None
    start = text.index('{', m.end())
    depth = 0
    for i in range(start, len(text)):
        depth += text[i] == '{'
        depth -= text[i] == '}'
        if depth == 0:
            return text[m.start():i + 1]
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--src', default='build/mesa/sources/mesa-26.2.0')
    src = Path(ap.parse_args().src) / 'src/amd/vulkan'
    queue = (src / 'radv_queue.c').read_text()
    cs = (src / 'winsys/ps5/radv_ps5_cs.c').read_text()
    winsys = (src / 'winsys/ps5/radv_ps5_winsys.c').read_text()

    emit = function_body(queue, 'radv_emit_tess_factor_ring')
    check(emit is not None, 'radv_emit_tess_factor_ring exists')
    if emit:
        guard = emit.find('if (device->ws->ctx_set_tess_factor_ring)')
        check(guard >= 0 and 'return;' in emit[guard:guard + 80], 'it returns when the winsys takes the ring itself')
        check(guard >= 0 and emit.find('ac_emit_cp_tess_rings') > guard, 'the guard is before the SET_UCONFIG emission')
        check(emit.find('radv_cs_add_buffer') < guard, 'the ring stays in the buffer list')
    check(queue.count('ac_emit_cp_tess_rings') == 1, 'no other caller emits the ring registers')
    check('ws->base.ctx_set_tess_factor_ring = radv_ps5_ctx_set_tess_factor_ring;' in winsys, 'the PS5 winsys provides the hook')
    check('radv_ps5_set_tess_factor_ring(ctx->tess_factor_ring_va, ctx->tess_factor_ring_size)' in cs
          and 'radv_ps5_set_hs_offchip_param(' in cs, 'the winsys still hands the ring and the off-chip size to AGC')
    submit = re.search(r'ctx_set_tess_factor_ring\(ctx,\s*radv_buffer_get_va\(queue->state\.tess_rings_bo\)\s*\+\s*'
                       r'pdev->info\.tess_offchip_ring_size,\s*pdev->info\.tess_factor_ring_size\)', queue)
    check(submit is not None, 'AGC gets the same base (va + offchip ring size) and size the preamble used to write')

    if failures:
        print('%d failure(s)' % failures)
        return 1
    print('radv-ps5-tess-regs.py: ok')
    return 0


if __name__ == '__main__':
    sys.exit(main())
