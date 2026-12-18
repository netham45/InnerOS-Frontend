#!/usr/bin/env python3
"""Patch 0106 host test: the SMEM null-PRT workaround's address control bit is a bit the console never maps.

ac_nir_fixup_smem_loads_null_prt masks the control bit out of every scalar load address (load_global_amd: the 64-bit address; load_ssbo, i.e. every
s_buffer_load: bit control_bit - 32 of the descriptor's second dword, the buffer base's high half). amdgpu reports the bit; the console reports nothing,
so radeon_info held 0 and the pass cleared address bit 32 of every uniform buffer base: a buffer at 0x41f2a00000 was read from 0x40f2a00000.
Checks on the patched sources that the winsys sets the bit above every mappable address (RADV_PS5_GPU_ADDRESS_LIMIT), that the pass still masks with the
expressions modelled here, and compiles those expressions for the bit the winsys sets (no address the console maps changes) and for 0 (the old state:
the bug is reproduced, so the model is not vacuous). Run after the full ordered Mesa prepare:
    python3 deps/mesa/tests/radv-ps5-smem-prt-control-bit.py [--src build/mesa/sources/mesa-26.2.0] [--cc cc]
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
struct state_t { uint8_t control_bit; };
/* the pass's two expressions; the shift count is taken mod 32 as x86 does for the unsigned shift the pass writes (a bit below 32 is the bug) */
static uint64_t global_masked(const struct state_t *state, uint64_t addr) { return addr & ~(1ull << state->control_bit); }
static uint32_t hi_masked(const struct state_t *state, uint32_t hi) { return hi & ~(1u << (((int)state->control_bit - 32) & 31)); }
static uint64_t ssbo_base(const struct state_t *state, uint64_t base) { return ((uint64_t)hi_masked(state, (uint32_t)(base >> 32)) << 32) | (uint32_t)base; }
int main(int argc, char **argv)
{
   (void)argc;
   struct state_t state = {(uint8_t)strtoul(argv[1], 0, 0)};
   const uint64_t addrs[] = {0x2fa0502a0ull, 0x4000000000ull, 0x40f2a00000ull, 0x41f2a00000ull, 0x411c4004d4ull, 0x414fe00004ull, 0x4229500000ull,
                             0x4300000000ull, 0x100f5e0000ull, 0x7fffffffffffull};
   for (unsigned i = 0; i < sizeof(addrs) / sizeof(addrs[0]); i++)
      printf("%llx ssbo=%llx global=%llx\n", (unsigned long long)addrs[i], (unsigned long long)ssbo_base(&state, addrs[i]),
             (unsigned long long)global_masked(&state, addrs[i]));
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
    platform = (amd / 'vulkan/winsys/ps5/radv_ps5_platform.h').read_text()
    fixup = (amd / 'common/nir/ac_nir_fixup_smem_loads_null_prt.c').read_text()

    m = re.search(r'info->address_prt_wa_control_bit = (\d+);', winsys)
    check(m is not None, 'the winsys sets address_prt_wa_control_bit')
    bit = int(m.group(1)) if m else 0
    lim = re.search(r'#define RADV_PS5_GPU_ADDRESS_LIMIT \(UINT64_C\(1\) << (\d+)\)', platform)
    check(lim is not None, 'the address limit is a power of two')
    limit_bit = int(lim.group(1)) if lim else 99
    check(bit >= limit_bit, 'the control bit %d is above every mappable address (limit bit %d)' % (bit, limit_bit))
    check(bit >= 32, 'the load_ssbo form of the pass needs a bit in the high dword')
    check('assert(UINT64_C(1) << info->address_prt_wa_control_bit >= RADV_PS5_GPU_ADDRESS_LIMIT);' in winsys, 'the winsys asserts the bit against the limit')

    check('nir_iand_imm(b, src, ~bit)' in fixup and 'uint64_t bit = (1ull << state->control_bit);' in fixup, 'the load_global_amd mask is the modelled one')
    check('nir_iand_imm(b, nir_channel(b, src, 1), ~(1u << (state->control_bit - 32)))' in fixup, 'the load_ssbo mask is the modelled one')

    with tempfile.TemporaryDirectory(prefix='prtbit-') as tmp:
        src = Path(tmp) / 't.c'
        exe = Path(tmp) / 't'
        src.write_text('#include <stdlib.h>\n' + HARNESS)
        subprocess.run([args.cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', str(src), '-o', str(exe)], check=True, timeout=120)

        def run(b):
            out = subprocess.run([str(exe), str(b)], check=True, capture_output=True, text=True, timeout=30).stdout.splitlines()
            return [tuple(int(x.split('=')[-1], 16) if '=' in x else int(x, 16) for x in l.split()) for l in out]

        fixed = run(bit)
        old = run(0)
    for addr, ssbo, glob in fixed:
        check(ssbo == addr and glob == addr, 'bit %d leaves 0x%x unchanged (ssbo 0x%x, global 0x%x)' % (bit, addr, ssbo, glob))
    by = {a: (s, g) for a, s, g in old}
    check(by[0x41f2a00000][0] == 0x40f2a00000, 'the old state (bit 0) reads a buffer at 0x41f2a00000 from 0x40f2a00000')
    check(by[0x40f2a00000][0] == 0x40f2a00000, 'the old state leaves a buffer below 4 GiB alone')
    check(by[0x4229500000][0] == 0x4229500000, 'the old state leaves bit-32-clear addresses alone (0x42...)')

    print('radv-ps5-smem-prt-control-bit: %s' % ('FAILED %d' % failures if failures else 'ok'))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
