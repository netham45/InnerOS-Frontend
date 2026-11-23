#!/usr/bin/env python3
"""Host test for deps/mesa/patches/0020: extracts radv_ps5_direct_alloc/_release (and their dlsym lookup) from the patch, compiles them against fake
SDK + gpud exports (radv-dmem-helpers.c) and runs it; then three mutants of the extracted block must each fail.   usage: radv-dmem-helpers.py"""
import subprocess, sys, tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
PATCH = HERE.parent / 'patches' / '0020-ps5-radv-direct-memory-from-the-gpu-balloon.patch'
MUTANTS = [
 ('no arena first', 'if (radv_ps5_dmem_alloc && radv_ps5_dmem_alloc(bytes, alignment, &dmem) == 0) {', 'if (0) {'),
 ('a refused free is taken as consumed', 'if (radv_ps5_dmem_free && radv_ps5_dmem_free((uint64_t)physical, bytes) == 0)\n      return;', 'if (radv_ps5_dmem_free) {\n      radv_ps5_dmem_free((uint64_t)physical, bytes);\n      return;\n   }'),
 ('an arena range is also released to the SDK', 'if (radv_ps5_dmem_free && radv_ps5_dmem_free((uint64_t)physical, bytes) == 0)\n      return;', 'if (radv_ps5_dmem_free)\n      radv_ps5_dmem_free((uint64_t)physical, bytes);'),
]

def block():
    lines = [l[1:] for l in PATCH.read_text().splitlines() if l.startswith('+') and not l.startswith('+++')]
    text = '\n'.join(lines)
    a = text.index('static int (*radv_ps5_dmem_alloc)')
    end = 'sceKernelReleaseDirectMemory(physical, bytes);\n}\n'
    b = text.index(end, a) + len(end)
    return text[a:b]

def run(code, tmp, name):
    d = Path(tmp) / name
    d.mkdir()
    (d / 'helpers.inc').write_text(code)
    exe = d / 't'
    subprocess.run(['gcc', '-w', '-O1', '-rdynamic', '-I', str(d), str(HERE / 'radv-dmem-helpers.c'), '-o', str(exe), '-ldl'], check=True)
    r = subprocess.run([str(exe)], capture_output=True, text=True)
    print('%-44s rc=%d %s' % (name, r.returncode, r.stdout.strip() or (r.stderr.strip().splitlines() or [''])[-1]))
    return r.returncode

def main():
    code = block()
    with tempfile.TemporaryDirectory() as t:
        if run(code, t, 'patched'):
            sys.exit('FAIL: the helpers of patch 0020 do not pass')
        for i, (name, old, new) in enumerate(MUTANTS):
            if code.count(old) != 1:
                sys.exit('mutant pattern not found: ' + name)
            if run(code.replace(old, new), t, 'mutant%d' % i) == 0:
                sys.exit('FAIL: mutant survived: ' + name)
    print('radv dmem helpers: 3 mutants killed')

main()
