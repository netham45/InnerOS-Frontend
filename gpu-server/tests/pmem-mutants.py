#!/usr/bin/env python3
"""Failing mutants of the P-MEM fixes (the host proofs must break when a fix is taken out).

  gpu-server/tests/pmem-mutants.py [--only NAME] [--keep]       (host; calls env/run for the GL runs, which need the pinned container)

Each mutant is a copy of this checkout with ONE edit that puts the old behaviour back, built with tests/pmem-build.sh and judged by conformance/pmem.py
(--expect growth: the measurements must break the flat expectation) or, for the pool, by the fake-SDK tests (they must fail).  The unmutated tree is
built and judged first (--expect flat) so a mutant that fails for another reason cannot pass.  Nothing in the real tree is touched.

  vrend-scratch-always-malloc   patch 0063: every transfer temp buffer is a malloc/free again            (model: map and RSS grow; counters: heap_allocs ~ ops)
  vrend-scratch-no-trim         the scratch is never given back at context/renderer end                 (counters: live_bytes != 0 after the last client left)
  payload-always-malloc         vtest.c: every request buffer is a one-off malloc again                 (counters: heap_allocs ~ ops)
  payload-pool-leak             vtest.c: the connection's request buffer is not freed with the connection (counters: live_bytes != 0)
  pool-grant-per-allocation     ps5_venus_pool.h: no grant at chunk map, none recorded                   (ps5-venus-pool/grow/balloon tests fail)
  pool-grant-claimed-on-refusal ps5_venus_pool.h: a refused grant is still reported as granted           (ps5-venus-pool test fails)
"""
import argparse, os, shutil, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
B = ROOT / 'build/pmem'

# name, file (relative to the checkout), old text, new text, pmem.py extra args
GL_MUTANTS = [
    ('vrend-scratch-always-malloc', 'VKR:src/vrend/vrend_renderer.c',
     'if (bytes <= VREND_SCRATCH_KEEP && !__atomic_exchange_n', 'if (0 && bytes <= VREND_SCRATCH_KEEP && !__atomic_exchange_n', ['--model']),
    ('vrend-scratch-no-trim', 'VKR:src/vrend/vrend_renderer.c',
     'static void vrend_scratch_trim(void)\n{\n', 'static void vrend_scratch_trim(void)\n{\n   return;\n', []),
    ('payload-always-malloc', 'gpu-server/vtest/vtest.c',
     '#define PAYLOAD_KEEP_BYTES (1u << 20)', '#define PAYLOAD_KEEP_BYTES 0u', []),
    ('payload-pool-leak', 'gpu-server/vtest/vtest.c',
     '    payload_pool_free(&payload_pool);\n', '', []),
]
POOL_MUTANTS = [
    ('pool-grant-per-allocation', 'gpu-server/vtest/ps5_venus_pool.h',
     '    ps5wl_venus_c0.gpu_granted = ps5wl_venus_grant_gpu(mapping, length);\n', '', ['ps5-venus-pool.c']),
    ('pool-grant-claimed-on-refusal', 'gpu-server/vtest/ps5_venus_pool.h',
     '    return rc == 0;\n}', '    return true;\n}', ['ps5-venus-pool.c']),
]


def sh(cmd, **kw):
    return subprocess.run(cmd, text=True, capture_output=True, **kw)


def copy_tree(dst):
    shutil.rmtree(dst, ignore_errors=True)
    for d in ('gpu-server', 'common', 'compositor'):
        shutil.copytree(ROOT / d, dst / d, ignore=shutil.ignore_patterns('__pycache__', '*.pyc'))
    (dst / 'build').symlink_to(ROOT / 'build')


def mutate(tree, rel, old, new):
    p = tree / rel
    text = p.read_text()
    if old not in text:
        sys.exit(f'mutant text not found in {rel}: {old!r}')
    p.write_text(text.replace(old, new, 1))


def judge_gl(name, tree, expect, extra, env=None):
    exe = sh([str(ROOT / 'gpu-server/tests/pmem-build.sh'), name, str(tree)], env=dict(os.environ, **(env or {})))
    if exe.returncode:
        sys.exit(f'{name}: BUILD FAILED (a build failure is not a killed mutant)\n{exe.stderr[-1500:]}')
    gpud = exe.stdout.strip().splitlines()[-1]
    r = sh([str(ROOT / 'env/run'), 'python3', 'conformance/pmem.py', '--gpud', gpud, '--expect', expect, '--sessions', '1', '--out', str(B / f'run-{name}')] + extra,
           cwd=ROOT)
    tail = [l for l in r.stdout.splitlines() if 'check' in l or 'FAIL' in l or 'RESULT' in l or 'counters' in l]
    print('\n'.join('    ' + l for l in tail))
    return r.returncode == 0


def pool_test(tree, test):
    exe = B / f'pooltest-{test}'
    cc = sh(['cc', '-std=gnu11', '-D_POSIX_C_SOURCE=200809L', f'-I{tree}/gpu-server/include', f'-I{tree}/gpu-server/core', f'-I{tree}/gpu-server',
             str(tree / 'gpu-server/tests' / test), '-o', str(exe), '-pthread'])
    if cc.returncode:
        print(cc.stderr[-1500:])
        return None
    return sh([str(exe)]).returncode == 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--only')
    ap.add_argument('--keep', action='store_true')
    a = ap.parse_args()
    B.mkdir(parents=True, exist_ok=True)
    bad = []
    if not a.only or a.only == 'baseline':
        base = B / 'mut-baseline'
        copy_tree(base)
        ok = judge_gl('mutbase', base, 'flat', ['--model'])
        print(f'baseline (unmutated, model): {"PASS" if ok else "FAIL"}')
        if not ok:
            sys.exit('the unmutated tree does not pass; mutant results would mean nothing')
        for t in ('ps5-venus-pool.c', 'ps5-venus-grow.c', 'ps5-venus-balloon.c'):
            ok = pool_test(base, t)
            print(f'baseline {t}: {"PASS" if ok else "FAIL"}')
            if not ok:
                sys.exit('the unmutated pool test does not pass')
    for name, rel, old, new, extra in GL_MUTANTS:
        if a.only and a.only != name:
            continue
        tree = B / f'mut-{name}'
        copy_tree(tree)
        env = {}
        if rel.startswith('VKR:'):      # a text edit of the patched virglrenderer source, applied by pmem-build.sh after the patches
            env = {'PMEM_VKR_MUTATE_FILE': rel[4:], 'PMEM_VKR_MUTATE_OLD': old, 'PMEM_VKR_MUTATE_NEW': new}
        else:
            mutate(tree, rel, old, new)
        killed = judge_gl(f'mut-{name}', tree, 'growth', extra, env)
        print(f'mutant {name}: {"KILLED (the proofs break)" if killed else "SURVIVED"}')
        if not killed:
            bad.append(name)
        if not a.keep:
            shutil.rmtree(tree, ignore_errors=True)
    for name, rel, old, new, tests in POOL_MUTANTS:
        if a.only and a.only != name:
            continue
        tree = B / f'mut-{name}'
        copy_tree(tree)
        mutate(tree, rel, old, new)
        results = [pool_test(tree, t) for t in tests]
        killed = any(r is False for r in results)
        print(f'mutant {name}: {"KILLED (the pool test fails)" if killed else "SURVIVED"} {results}')
        if not killed:
            bad.append(name)
        if not a.keep:
            shutil.rmtree(tree, ignore_errors=True)
    print('PMEM_MUTANTS_RESULT ' + ('PASS' if not bad else 'FAIL survivors=' + ','.join(bad)))
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
