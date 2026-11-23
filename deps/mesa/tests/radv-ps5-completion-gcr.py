#!/usr/bin/env python3
"""The PS5 RADV winsys ends every submission with RELEASE_MEM; its GCR (cache action) bits must include the amdgpu kernel's gfx10 fence set
(gfx_v10_0_ring_emit_fence: GL2_WB | GLM_INV | GLM_WB | SEQ, GLM_INV only together with GLM_WB) plus the vector/L1/L2 invalidates ps5vk uses.

usage: radv-ps5-completion-gcr.py [radv_ps5_cs.c]     default: the post-image of patch 0021 (hermetic); a path checks the patched tree.
Evaluates the real RADV_PS5_GCR_* macros of the source and builds the RELEASE_MEM header dword exactly as radv_ps5_completion_words does."""
import re, sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
PATCH = next((HERE.parent / 'patches').glob('0021-ps5-radv-completion-packet-*.patch'))

# amdgpu (drivers/gpu/drm/amd/include/soc15d.h), bits of the RELEASE_MEM header dword
AMDGPU = dict(GLM_WB=1 << 12, GLM_INV=1 << 13, GLV_INV=1 << 14, GL1_INV=1 << 15, GL2_US=1 << 16, GL2_DISCARD=1 << 19,
              GL2_INV=1 << 20, GL2_WB=1 << 21, SEQ=1 << 22)
FENCE_SET = AMDGPU['GL2_WB'] | AMDGPU['GLM_INV'] | AMDGPU['GLM_WB'] | AMDGPU['SEQ']
PS5_INVALIDATES = AMDGPU['GLV_INV'] | AMDGPU['GL1_INV'] | AMDGPU['GL2_INV']


def header_dword(text):
    defs = {}
    for m in re.finditer(r'^\s*#define\s+(RADV_PS5_(?:GCR_\w+|COMPLETION_GCR|COMPLETION_EVENT))\b(.*?)(?=\n\s*#define|\n\n|\nstatic|\Z)', text, re.S | re.M):
        defs[m.group(1)] = m.group(2).replace('\\\n', ' ').strip()

    def ev(name):
        expr = re.sub(r'(\d+)u\b', r'\1', defs[name])
        expr = re.sub(r'/\*.*?\*/', '', expr, flags=re.S)
        return eval(re.sub(r'RADV_PS5_\w+', lambda m: str(ev(m.group(0))), expr))
    return (ev('RADV_PS5_COMPLETION_GCR') << 12) | (5 << 8) | ev('RADV_PS5_COMPLETION_EVENT')


def main():
    text = Path(sys.argv[1]).read_text() if len(sys.argv) > 1 else '\n'.join(l[1:] for l in PATCH.read_text().split('\n') if l[:1] in ('+', ' ') and not l.startswith('+++')) + '\n'
    dword = header_dword(text)
    gcr = dword & 0x1fff000
    want = FENCE_SET | PS5_INVALIDATES
    print('RELEASE_MEM header dword %#x, GCR bits %#x, required %#x' % (dword, gcr, want))
    assert dword & 0xff == 20 and (dword >> 8) & 0xf == 5, 'event/index changed'
    assert gcr & want == want, 'missing GCR bits %#x' % (want & ~gcr)
    assert not gcr & AMDGPU['GLM_INV'] or gcr & AMDGPU['GLM_WB'], 'GLM_INV without GLM_WB'
    assert gcr & ~(sum(AMDGPU.values())) == 0, 'unknown GCR bits %#x' % (gcr & ~sum(AMDGPU.values()))
    print('ok')


main()
