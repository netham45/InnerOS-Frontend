#!/usr/bin/env python3
"""Host test for deps/mesa/patches/0025 (RADV PS5 winsys P-MEM counters, ps5wl_radv_pmem_stats, and the once-per-pool GPU grant).

Drives the HOST-MODEL RADV (the PS5 winsys over the model platform) through the Vulkan API with radv-pmem-counters.c and checks the counters
in three modes of ps5wl_venus_gpu_granted (absent / answering 0 / answering 1); then rebuilds the driver with one counter broken at a time
(mutants) and requires every mutant to fail.

Needs a private host-model build of the PATCHED tree that exports ps5wl_radv_pmem_stats (the host model's version script is
src/vulkan/vulkan.sym: apply 0025b-export-pmem-stats-host-model.patch to that private tree):
    env/run build/pmem/mk-host-model.sh                       (build/pmem/mesa-src -> build/pmem/mesa-host-model)
usage (inside the build container):
    env/run python3 deps/mesa/tests/radv-pmem-counters.py [--src build/pmem/mesa-src] [--build build/pmem/mesa-host-model] [--no-mutants]
"""
import argparse, os, re, shutil, subprocess, sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
PATCH = ROOT / 'deps/mesa/patches/0025-ps5-radv-memory-counters-and-pool-grant.patch'
HEADER = ROOT / 'gpu-server/include/ps5wl_pmem.h'
WS = 'src/amd/vulkan/winsys/ps5/'

MUTANTS = [
    # (name, file, old, new, count of occurrences expected)
    ('bo_destroys not counted', WS + 'radv_ps5_bo.c', '   RADV_PS5_PMEM_ADD(bo_destroys, 1);\n', '', 1),
    ('bo_live bytes not released', WS + 'radv_ps5_bo.c', '   RADV_PS5_PMEM_SUB(bo_live_bytes, bo->memory.bytes);\n', '', 1),
    ('host dmem free not counted', WS + 'radv_ps5_platform.c',
     '      return;\n   RADV_PS5_PMEM_ADD(dmem_frees, 1);\n   if (radv_ps5_window_contains(', '      return;\n   if (radv_ps5_window_contains(', 1),
    ('host grant not counted', WS + 'radv_ps5_platform.c', '   RADV_PS5_PMEM_ADD(gpu_grants, 1);\n   RADV_PS5_PMEM_ADD(gpu_grant_bytes, bytes);\n   return true;',
     '   return true;', 1),
    ('pool-granted import is granted anyway', WS + 'radv_ps5_bo.c', '   if (radv_ps5_pool_granted(pointer, size))\n', '   if (0)\n', 1),
    ('import not counted', WS + 'radv_ps5_bo.c', '   RADV_PS5_PMEM_ADD(imports, 1);\n', '', 1),
    ('stream destroy does not count the current chunk', WS + 'radv_ps5_cs.c',
     '   RADV_PS5_PMEM_ADD(cs_chunk_frees, 1);\n   RADV_PS5_PMEM_SUB(cs_chunk_live_bytes, (uint64_t)cs->base.max_dw * sizeof(uint32_t));\n', '', 1),
    ('submission not counted', WS + 'radv_ps5_cs.c', '   RADV_PS5_PMEM_ADD(submissions, 1);\n', '', 1),
    ('dedicated range not counted', WS + 'radv_ps5_cs.c', '      RADV_PS5_PMEM_ADD(submission_dedicated, 1);\n', '', 1),
]


def sh(cmd, **kw):
    return subprocess.run(cmd, text=True, capture_output=True, **kw)


def patch_struct():
    added = '\n'.join(l[1:] for l in PATCH.read_text().splitlines() if l.startswith('+') and not l.startswith('+++'))
    m = re.search(r'struct ps5wl_radv_pmem \{.*?\n\};', added, re.S)
    if not m:
        sys.exit('FAIL: struct ps5wl_radv_pmem is not in the patch')
    return m.group(0)


def fields(text):
    body = text[text.index('{') + 1:text.rindex('}')]
    body = re.sub(r'/\*.*?\*/', '', body, flags=re.S)
    out = []
    for decl in body.split(';'):
        decl = decl.strip()
        if decl.startswith('uint64_t'):
            out += [x.strip() for x in decl[len('uint64_t'):].split(',') if x.strip()]
    return out


def run_modes(drv, icd, tmp, label):
    results = []
    for mode in ('absent', 'zero', 'one'):
        env = dict(os.environ)
        pre = [str(tmp / 'budget.so')] if mode == 'absent' else [str(tmp / 'granted.so')]
        env['LD_PRELOAD'] = ':'.join(pre)
        env['PS5WL_TEST_GRANTED'] = '1' if mode == 'one' else '0'
        r = subprocess.run([str(drv), str(icd), mode], text=True, capture_output=True, env=env)
        lines = [l for l in r.stdout.splitlines() if l.startswith(('RADV_PMEM', 'FATAL', 'FAIL', '  FAIL'))]
        results.append((mode, r.returncode, lines))
        if label == 'patched':
            print('\n'.join(r.stdout.splitlines()))
            print()
    return results


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--src', default=str(ROOT / 'build/pmem/mesa-src'))
    ap.add_argument('--build', default=str(ROOT / 'build/pmem/mesa-host-model'))
    ap.add_argument('--no-mutants', action='store_true')
    args = ap.parse_args()
    src, build = Path(args.src), Path(args.build)
    icd = build / 'src/amd/vulkan/libvulkan_radeon.so'
    if os.environ.get('PS5WL_BUILD_ENV') != '1':
        sys.exit('run through env/run (the model driver needs the container libc)')

    # 1. the struct the winsys exports is the struct the GPU server reads
    struct = patch_struct()
    ours, theirs = fields(struct), fields(re.search(r'struct ps5wl_radv_pmem \{.*?\n\};', HEADER.read_text(), re.S).group(0))
    if ours != theirs:
        print('FAIL: gpu-server/include/ps5wl_pmem.h struct ps5wl_radv_pmem differs from the winsys copy:')
        print('  header :', theirs)
        print('  winsys :', ours)
        print('  missing in header:', [f for f in ours if f not in theirs], ' missing in winsys:', [f for f in theirs if f not in ours])
        status = 1
    else:
        print('layout: ps5wl_pmem.h and the winsys agree (%d fields: %s)' % (len(ours), ', '.join(ours)))
        status = 0

    tmp = ROOT / 'build/pmem/t'
    tmp.mkdir(parents=True, exist_ok=True)
    (tmp / 'ps5wl_radv_pmem.inc').write_text('#include <stdint.h>\n' + struct + '\n')
    for cmd in (['gcc', '-O1', '-Wall', '-I', str(tmp), '-I', str(src / 'include'), str(HERE / 'radv-pmem-counters.c'), '-o', str(tmp / 'drv'), '-ldl'],
                ['gcc', '-shared', '-fPIC', str(HERE / 'radv-pmem-granted.c'), '-o', str(tmp / 'budget.so')],
                ['gcc', '-shared', '-fPIC', '-DWITH_GRANTED', str(HERE / 'radv-pmem-granted.c'), '-o', str(tmp / 'granted.so')]):
        r = sh(cmd)
        if r.returncode:
            sys.exit('FAIL: ' + ' '.join(cmd) + '\n' + r.stderr)

    # 2. the patched driver
    if not icd.exists():
        sys.exit('FAIL: %s does not exist (build it: env/run build/pmem/mk-host-model.sh)' % icd)
    res = run_modes(tmp / 'drv', icd, tmp, 'patched')
    for mode, rc, lines in res:
        print('patched  %-7s rc=%d %s' % (mode, rc, lines[-1] if lines else ''))
        status |= rc != 0
    if status:
        sys.exit('FAIL: the patched driver does not pass')

    if args.no_mutants:
        return

    # 3. mutants: break one counter in the (private) source tree, relink, run, restore
    survivors = []
    try:
        for name, rel, old, new, count in MUTANTS:
            path = src / rel
            text = path.read_text()
            if text.count(old) != count:
                sys.exit('mutant pattern not found %d time(s): %s' % (count, name))
            path.write_text(text.replace(old, new, 1))
            try:
                r = sh(['ninja', '-C', str(build), 'src/amd/vulkan/libvulkan_radeon.so'])
                if r.returncode:
                    sys.exit('mutant does not build: %s\n%s' % (name, r.stdout[-2000:]))
                mutant_icd = tmp / 'mutant-libvulkan_radeon.so'
                shutil.copyfile(icd, mutant_icd)
            finally:
                path.write_text(text)
            killed = [(m, rc, l) for m, rc, l in run_modes(tmp / 'drv', mutant_icd, tmp, 'mutant') if rc != 0]
            first = killed[0] if killed else None
            print('mutant   %-52s %s' % (name, ('killed by %s: %s' % (first[0], first[2][0] if first[2] else 'rc=%d' % first[1])) if first else 'SURVIVED'))
            if not killed:
                survivors.append(name)
    finally:
        sh(['ninja', '-C', str(build), 'src/amd/vulkan/libvulkan_radeon.so'])
    if survivors:
        sys.exit('FAIL: mutants survived: ' + ', '.join(survivors))
    print('radv pmem counters: patched passes in 3 modes, %d mutants killed' % len(MUTANTS))


main()
