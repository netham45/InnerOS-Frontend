#!/usr/bin/env python3
"""Patch 0111 host test: the console writes no register its GC 10.1.3 lacks (PA_CL_VRS_CNTL, GE_VRS_RATE, DB_VRS_OVERRIDE_CNTL, SX_PS_DOWNCONVERT_CONTROL).

The console is described as GFX10.3 but has no VRS (has_vrs) and no RB+ (rbplus_allowed), both taken from Mesa's GFX1013 model. RADV's GFX10.3 paths tested the level, so
the FSR state (radv_emit_fsr_state, radv_emit_override_vrs_state, EN_VRS_RATE) and SX_PS_DOWNCONVERT_CONTROL were written on every rendering. Checks on the patched sources:
 - the premise: Mesa's Navi10 and GFX10.3 register-shadowing tables differ in exactly two context registers, 0x028750 and 0x028848 (ac_shadowed_regs.c), so those are the
   registers GFX10.3 has and Navi10 lacks;
 - radv_emit_fsr_state and radv_emit_override_vrs_state return early without has_vrs; every write of PA_CL_VRS_CNTL, GE_VRS_RATE and DB_VRS_OVERRIDE_CNTL in
   radv_cmd_buffer.c sits inside one of them; VGT_DRAW_PAYLOAD_CNTL's EN_VRS_RATE follows has_vrs;
 - the GFX10 graphics preamble writes SX_PS_DOWNCONVERT_CONTROL only with rbplus_allowed (the GFX12 preamble still always does).
The same checks run on mutants of the sources (each guard removed) and must fail there, so the test is not vacuous. Run after the full ordered Mesa prepare:
    python3 deps/mesa/tests/radv-ps5-no-gfx103-vrs-regs.py [--src build/mesa/sources/mesa-26.2.0]
"""
import argparse
import re
import sys
from pathlib import Path


def function_span(text, name):
    """(start, end) of the function definition `name(` at the start of a line: from its return-type line to the closing brace."""
    m = re.search(r'^%s\(' % re.escape(name), text, re.M)
    if m is None:
        return None
    brace = text.index('{', m.end())
    depth = 0
    for i in range(brace, len(text)):
        if text[i] == '{':
            depth += 1
        elif text[i] == '}':
            depth -= 1
            if depth == 0:
                return m.start(), i + 1
    return None


def shadow_difference(text):
    """The addresses in the GFX10.3 context shadow ranges and not in Navi10's, and the other way round, plus the same for the user-config ranges."""
    src = text.split('\n')
    heads = [(m.group(1), i + 1) for i, l in enumerate(src) for m in [re.match(r'static const struct ac_reg_range (\w+)\[\]', l)] if m]

    def table(name):
        start = dict(heads)[name]
        later = [l for _, l in heads if l > start]
        body = '\n'.join(src[start - 1:(later[0] - 1) if later else len(src)])
        addrs = set()
        for m in re.finditer(r'\{\s*R_([0-9A-F]{6})_\w+,\s*(?:R_([0-9A-F]{6})_\w+\s*-\s*R_([0-9A-F]{6})_\w+\s*\+\s*4|(\d+))\s*,?\s*\}', body):
            start_addr = int(m.group(1), 16)
            size = (int(m.group(2), 16) - int(m.group(3), 16) + 4) if m.group(2) else int(m.group(4))
            addrs.update(range(start_addr, start_addr + size, 4))
        return addrs

    out = {}
    for kind in ('Context', 'UserConfig'):
        nv, g = table('Nv10%sShadowRange' % kind), table('Gfx103%sShadowRange' % kind)
        out[kind] = (sorted(g - nv), sorted(nv - g))
    return out


def check_sources(cmd, preamble):
    """The failures of the 0111 rules on radv_cmd_buffer.c's and ac_cmdbuf.c's text."""
    bad = []
    spans = {n: function_span(cmd, n) for n in ('radv_emit_fsr_state', 'radv_emit_override_vrs_state', 'gfx103_emit_vgt_draw_payload_cntl')}
    for n, s in spans.items():
        if s is None:
            bad.append('%s not found' % n)
    if bad:
        return bad
    for n in ('radv_emit_fsr_state', 'radv_emit_override_vrs_state'):
        a, b = spans[n]
        head = cmd[a:b][:900]
        if not re.search(r'if \(([^)]*\|\| )?!pdev->info\.has_vrs\)\s*return;', head):
            bad.append('%s does not return early without has_vrs' % n)
    a, b = spans['gfx103_emit_vgt_draw_payload_cntl']
    if 'S_028A98_EN_VRS_RATE(pdev->info.has_vrs)' not in cmd[a:b]:
        bad.append('EN_VRS_RATE does not follow has_vrs')
    for reg in ('R_028848_PA_CL_VRS_CNTL', 'R_03098C_GE_VRS_RATE', 'R_028064_DB_VRS_OVERRIDE_CNTL'):
        for m in re.finditer(r'radeon_(?:opt_)?set_(?:uconfig|context)_reg\(%s' % reg, cmd):
            if not any(spans[n][0] <= m.start() < spans[n][1] for n in ('radv_emit_fsr_state', 'radv_emit_override_vrs_state')):
                bad.append('a write of %s is outside the guarded functions' % reg)
    g10 = function_span(preamble, 'gfx10_init_graphics_preamble_state')
    g12 = function_span(preamble, 'gfx12_init_graphics_preamble_state')
    if g10 is None or g12 is None:
        return bad + ['the GFX10/GFX12 preamble functions not found']
    body10 = preamble[g10[0]:g10[1]]
    m = re.search(r'if \(([^)]*)\)\s*ac_pm4_set_reg\(pm4, R_028750_SX_PS_DOWNCONVERT_CONTROL', body10)
    if m is None or 'info->rbplus_allowed' not in m.group(1) or 'info->gfx_level >= GFX10_3' not in m.group(1):
        bad.append('the GFX10 preamble writes SX_PS_DOWNCONVERT_CONTROL without rbplus_allowed')
    if not re.search(r'^\s*ac_pm4_set_reg\(pm4, R_028750_SX_PS_DOWNCONVERT_CONTROL, 0xff\);', preamble[g12[0]:g12[1]], re.M):
        bad.append('the GFX12 preamble no longer writes SX_PS_DOWNCONVERT_CONTROL')
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--src', default='build/mesa/sources/mesa-26.2.0')
    args = ap.parse_args()
    amd = Path(args.src) / 'src/amd'
    cmd = (amd / 'vulkan/radv_cmd_buffer.c').read_text()
    preamble = (amd / 'common/ac_cmdbuf.c').read_text()
    shadow = (amd / 'common/ac_shadowed_regs.c').read_text()
    failures = 0

    def check(cond, what):
        nonlocal failures
        if not cond:
            failures += 1
            print('FAIL', what)

    diff = shadow_difference(shadow)
    check(diff['Context'] == ([0x28750, 0x28848], []), 'GFX10.3 has exactly 0x028750 and 0x028848 more context registers than Navi10 (got %s)' % [[hex(a) for a in x] for x in diff['Context']])
    check(diff['UserConfig'][0] == [], 'GFX10.3 has no user-config register Navi10 lacks')

    for what in check_sources(cmd, preamble):
        check(False, what)

    # mutants: every guard removed must be reported
    mutants = {
        'fsr guard': (cmd.replace('/* PA_CL_VRS_CNTL and GE_VRS_RATE are GFX10.3\'s: a GPU without VRS (has_vrs) has no such registers. */\n   if (!pdev->info.has_vrs)\n      return;\n', ''), preamble),
        'override guard': (cmd.replace('if (pdev->info.gfx_level < GFX10_3 || !pdev->info.has_vrs)', 'if (pdev->info.gfx_level < GFX10_3)'), preamble),
        'payload': (cmd.replace('S_028A98_EN_VRS_RATE(pdev->info.has_vrs)', 'S_028A98_EN_VRS_RATE(pdev->info.gfx_level >= GFX10_3)'), preamble),
        'downconvert': (cmd, preamble.replace('if (info->gfx_level >= GFX10_3 && info->rbplus_allowed)', 'if (info->gfx_level >= GFX10_3)')),
    }
    for name, (c, p) in mutants.items():
        changed = (c != cmd) or (p != preamble)
        check(changed, 'mutant %s changes the source (the patched text is not what the test expects)' % name)
        check(changed and bool(check_sources(c, p)), 'mutant %s is caught' % name)

    print('radv-ps5-no-gfx103-vrs-regs: %s' % ('FAILED %d' % failures if failures else 'ok'))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
