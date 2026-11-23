#!/usr/bin/env python3
"""Mutation check for the balloon part of gpu-server/core/gpu_budget.c: each mutant must make tests/ps5-gpu-budget.c FAIL."""
import os, subprocess, sys, tempfile
HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, '..', 'core', 'gpu_budget.c')
TEST = os.path.join(HERE, 'ps5-gpu-budget.c')
MUTANTS = [
 ('admission ignores the balloon capacity', 'uint64_t limit = budget.direct_limit_bytes + budget.balloon_capacity_bytes;', 'uint64_t limit = budget.direct_limit_bytes;'),
 ('balloon-backed live bytes widen the SDK limit', 'budget.direct_live_bytes - budget.balloon_in_use_bytes : 0;', 'budget.direct_live_bytes : 0;'),
 ('in_use is not clamped to the capacity', 'budget.balloon_in_use_bytes = in_use > capacity ? capacity : in_use;', 'budget.balloon_in_use_bytes = in_use;'),
 ('capacity overflow wraps', 'if (limit < budget.direct_limit_bytes) limit = UINT64_MAX;', ''),
 ('the capacity is not stored', 'budget.balloon_capacity_bytes = capacity;', 'budget.balloon_capacity_bytes = 0;'),
]
def build(src, exe):
    return subprocess.run(['cc', '-std=gnu11', '-O1', '-pthread', '-w', '-D_POSIX_C_SOURCE=200809L', '-I', os.path.join(HERE, '..', 'include'), TEST, src, '-o', exe], capture_output=True, text=True)
def run(exe):
    r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
    return ('SURVIVED' if r.returncode == 0 else 'DEAD'), (r.stderr.strip().splitlines() or [''])[-1]
orig = open(SRC).read(); bad = 0
with tempfile.TemporaryDirectory() as tmp:
    assert not build(SRC, tmp + '/base').returncode
    st, m = run(tmp + '/base'); print('baseline:', st, m)
    if st != 'SURVIVED': sys.exit(2)
    for i, (name, old, new) in enumerate(MUTANTS):
        if orig.count(old) != 1: print('pattern not unique:', name); sys.exit(2)
        p = '%s/m%d.c' % (tmp, i); open(p, 'w').write(orig.replace(old, new))
        b = build(p, tmp + '/m%d' % i)
        if b.returncode: print('BUILD-ERROR', name, b.stderr[-200:]); bad += 1; continue
        st, m = run(tmp + '/m%d' % i); print('%-9s %s  [%s]' % (st, name, m[-80:]))
        bad += st == 'SURVIVED'
print('%d mutants, %d survived' % (len(MUTANTS), bad)); sys.exit(1 if bad else 0)
