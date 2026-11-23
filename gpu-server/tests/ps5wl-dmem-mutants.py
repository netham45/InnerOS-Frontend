#!/usr/bin/env python3
"""Mutation check for gpu-server/dmem/ps5wl_dmem.c: each mutant must make tests/ps5wl-dmem.c FAIL.
usage: ps5wl-dmem-mutants.py [--cc CC]   (run from anywhere; paths are relative to this file)"""
import argparse, os, shutil, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
DMEM = os.path.join(HERE, '..', 'dmem')
TEST = os.path.join(HERE, 'ps5wl-dmem.c')

MUTANTS = [
 ('1 allocate from a PUTTING window',
  [('    w->state = W_PUTTING;\n    av_remove(i);\n', '    w->state = W_LENT;\n')]),
 ('2 PUT a window with live allocations',
  [('w->state == W_LENT && w->used == 0 && (now - w->idle_since) >= G.trim_ns',
    'w->state == W_LENT && (now - w->idle_since) >= G.trim_ns')]),
 ('3 skip the pa check', [('if (pa != expect) {', 'if (0) {')]),
 ('4 ignore epoch change', [('return G.epoch_valid && e != G.epoch;', 'return 0;')]),
 ('5 cross an extent boundary in one run',
  [('if (valid && base + s == ce && w->ext == cext) {', 'if (valid && base + s == ce) {')]),
 ('6 trim without waiting trim_ms',
  [('w->used == 0 && (now - w->idle_since) >= G.trim_ns', 'w->used == 0 && 1')]),
 ('7 allocate newest window first',
  [('for (i = G.av_head; i != NIL; i = G.win[i].av_next) {', 'for (i = G.av_tail; i != NIL; i = G.win[i].av_prev) {')]),
 ('8 revoke of a live window frees it',
  [('w->state == W_LENT && w->revoked && w->used == 0', 'w->state == W_LENT && w->revoked')]),
]

def run(cc, src, extra, tmp, name):
    exe = os.path.join(tmp, name)
    cmd = [cc, '-std=gnu11', '-O1', '-pthread', '-w', '-I', DMEM, TEST, src, '-o', exe]
    b = subprocess.run(cmd, capture_output=True, text=True)
    if b.returncode:
        return 'BUILD-ERROR', b.stderr[-400:]
    try:
        r = subprocess.run([exe], capture_output=True, text=True, timeout=180)
    except subprocess.TimeoutExpired:
        return 'DEAD(timeout)', ''
    last = (r.stderr.strip().splitlines() or r.stdout.strip().splitlines() or [''])[-1]
    return ('SURVIVED' if r.returncode == 0 else 'DEAD'), last

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--cc', default=os.environ.get('CC', 'cc'))
    a = ap.parse_args()
    orig = open(os.path.join(DMEM, 'ps5wl_dmem.c')).read()
    bad = 0
    with tempfile.TemporaryDirectory() as tmp:
        st, msg = run(a.cc, os.path.join(DMEM, 'ps5wl_dmem.c'), None, tmp, 'base')
        print('baseline:', st, msg)
        if st != 'SURVIVED':
            print('baseline must pass'); return 2
        for i, (name, edits) in enumerate(MUTANTS):
            s = orig
            for old, new in edits:
                if s.count(old) != 1:
                    print('mutant %s: pattern not unique/found: %r' % (name, old)); return 2
                s = s.replace(old, new)
            d = os.path.join(tmp, 'm%d' % i); os.mkdir(d)
            p = os.path.join(d, 'ps5wl_dmem.c'); open(p, 'w').write(s)
            st, msg = run(a.cc, p, None, d, 'm')
            print('mutant %-40s %-14s %s' % (name, st, msg))
            bad += not st.startswith('DEAD')
    print('ALL MUTANTS DEAD' if not bad else '%d MUTANT(S) NOT KILLED' % bad)
    return 1 if bad else 0

sys.exit(main())
