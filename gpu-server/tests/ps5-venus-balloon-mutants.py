#!/usr/bin/env python3
"""Mutation check for the arena path of gpu-server/vtest/ps5_venus_pool.h: each mutant must make tests/ps5-venus-balloon.c FAIL.
usage: ps5-venus-balloon-mutants.py [--cc CC]"""
import argparse, os, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
POOL = os.path.join(HERE, '..', 'vtest', 'ps5_venus_pool.h')
TEST = os.path.join(HERE, 'ps5-venus-balloon.c')
MUTANTS = [
 ('growth never asks the arena', 'if (!rc && ops->dmem_alloc) {', 'if (0) {'),
 ('a grown chunk is released to the SDK on trim', 'ps5wl_venus_dmem_release(ck->arena_free, ck->physical, len)', 'ps5wl_venus_dmem_release(NULL, ck->physical, len)'),
 ('a grown chunk is released to the SDK at the final release', 'ps5wl_venus_dmem_release(ck->arena_free, ck->physical, ck->length)', 'ps5wl_venus_dmem_release(NULL, ck->physical, ck->length)'),
 ('the chunk forgets it is arena memory', '.arena_free = arena ? ops->dmem_free : NULL,', '.arena_free = NULL,'),
 ('a misaligned run is used', 'if (!arc && dm >= 0 && !(dm & (int64_t)(PS5WL_VENUS_LEAF - 1))) {', 'if (!arc && dm >= 0) {'),
 ('a misaligned run is not given back', 'else if (!arc) ops->dmem_free(dm, len);', 'else if (!arc) {}'),
 ('a refused export releases the arena run to the SDK',
  'rc = ops->export_range(mapping, len, &handle);\n        if (rc || !handle) {\n            ps5wl_venus_pool.log("venus direct grow export refused rc=%d", rc);\n            sceKernelMunmap(mapping, len);\n            ps5wl_venus_dmem_release(arena ? ops->dmem_free : NULL, physical, len);',
  'rc = ops->export_range(mapping, len, &handle);\n        if (rc || !handle) {\n            ps5wl_venus_pool.log("venus direct grow export refused rc=%d", rc);\n            sceKernelMunmap(mapping, len);\n            ps5wl_venus_dmem_release(NULL, physical, len);'),
 ('an arena refusal does not fall back to the SDK', 'if (!rc && !arena) rc = ps5wl_venus_find_site(len, &site);', 'if (!rc && !arena) rc = ops->dmem_alloc ? -ENOMEM : ps5wl_venus_find_site(len, &site);'),
]
def build(cc, pool, exe):
    d = os.path.dirname(pool)
    src = open(TEST).read().replace('"../vtest/ps5_venus_pool.h"', '"%s"' % pool)
    t = os.path.join(os.path.dirname(exe), 't.c'); open(t, 'w').write(src)
    return subprocess.run([cc, '-std=c11', '-O1', '-pthread', '-w', '-D_POSIX_C_SOURCE=200809L', '-I', os.path.join(HERE, '..', 'include'),
                           '-I', os.path.join(HERE, '..', 'core'), '-I', os.path.join(HERE, '..', 'vtest'), t, '-o', exe], capture_output=True, text=True)
def run(exe):
    try: r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired: return 'DEAD(timeout)', ''
    return ('SURVIVED' if r.returncode == 0 else 'DEAD'), (r.stderr.strip().splitlines() or [''])[-1]
def main():
    ap = argparse.ArgumentParser(); ap.add_argument('--cc', default=os.environ.get('CC', 'cc')); a = ap.parse_args()
    orig = open(POOL).read(); bad = 0
    with tempfile.TemporaryDirectory() as tmp:
        b = build(a.cc, POOL, os.path.join(tmp, 'base'))
        if b.returncode: print(b.stderr[-800:]); return 2
        st, msg = run(os.path.join(tmp, 'base')); print('baseline:', st, msg)
        if st != 'SURVIVED': return 2
        for i, (name, old, new) in enumerate(MUTANTS):
            if orig.count(old) != 1: print('mutant %r: pattern not unique/found' % name); return 2
            d = os.path.join(tmp, 'm%d' % i); os.mkdir(d)
            p = os.path.join(d, 'ps5_venus_pool.h'); open(p, 'w').write(orig.replace(old, new))
            b = build(a.cc, p, os.path.join(d, 'm'))
            if b.returncode: print('BUILD-ERROR', name, b.stderr[-300:]); bad += 1; continue
            st, msg = run(os.path.join(d, 'm')); print('%-9s %s  [%s]' % (st, name, msg[-90:]))
            if st == 'SURVIVED': bad += 1
    print('%d mutants, %d survived/errored' % (len(MUTANTS), bad)); return 1 if bad else 0
sys.exit(main())
