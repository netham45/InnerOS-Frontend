#!/usr/bin/env python3
"""Mutation check for compositor/src/session_ps5_balloon.c and gpu-server/dmem/ps5wl_dmem.c: each mutant must make
compositor/tests/session-balloon-adapter.c FAIL.   usage: balloon-adapter-mutants.py [--cc CC] [--abi DIR]"""
import argparse, os, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, '..', '..')
AD = os.path.join(ROOT, 'compositor', 'src', 'session_ps5_balloon.c')
AR = os.path.join(ROOT, 'gpu-server', 'dmem', 'ps5wl_dmem.c')
TEST = os.path.join(HERE, 'session-balloon-adapter.c')

# (name, file, old, new): old must occur exactly once
MUTANTS = [
 ('PUT ENOENT in the same epoch is not mapped to EINVAL (the arena halts on a not-lent window)', AD,
  'if (rc == -ENOENT && sent != 0 && a.epoch == sent)', 'if (0)'),
 ('GET ENOMEM/ENXIO reach the arena as hard failures', AD, 'if (rc == -ENOMEM || rc == -ENXIO)', 'if (0)'),
 ('QUERY ENXIO is not "no balloon" (no SDK fallback)', AD, 'if (rc == -ENXIO)\n\t\treturn -ENOSYS;', 'if (0)\n\t\treturn -ENOSYS;'),
 ('GET carries no epoch', AD, 'a.epoch = (uint32_t)*epoch;', 'a.epoch = 0;'),
 ('PUT carries no epoch', AD, 'a.epoch = sent;', 'a.epoch = 0;'),
 ('QUERY carries no epoch', AD, 'a.epoch = (uint32_t)q->epoch;', 'a.epoch = 0;'),
 ('runs keep the core physical address (the arena sees a mismatch for everything)', AD, 'want_pa = expect;', 'want_pa = pa;'),
 ('frames off the extent are accepted', AD, 'if (pa - expect != B.pa_delta[j]) {', 'if (0) {'),
 ('runs are not cut at the extent boundary', AD, 'if (piece > B.goff[j] + B.ext[j].len - off)', 'if (0)'),
 ('a donation free after HALT is released to the SDK', AD, 'return 0;\n\t}\n\treturn -ENOENT;\n}\n\nint ps5wl_radv_dmem_alloc', 'return -ENOENT;\n\t}\n\treturn -ENOENT;\n}\n\nint ps5wl_radv_dmem_alloc'),
 ('a free with the arena stopped inside the donation is released to the SDK', AD, 'return in_donation(dmem, bytes) ? 0 : -ENOENT;', 'return -ENOENT;'),
 ('the CONFIG leaves the balloon disabled', AD, 'a.cfg_enable = 1u | (cfg->contig ? 2u : 0u);', 'a.cfg_enable = 0u | (cfg->contig ? 2u : 0u);'),
 ('the floor is not configured', AD, 'LKL_BALLOON_C_ENABLE | LKL_BALLOON_C_FLOOR |', 'LKL_BALLOON_C_ENABLE |'),
 ('capacity ignores the floor', AD, 'return B.ram_bytes > B.cfg.floor_bytes ? B.ram_bytes - B.cfg.floor_bytes : 0;', 'return B.ram_bytes;'),
 ('a returned window forgets its extent (arena)', AR,
  '        uint16_t ext = w->ext;                       /* the window -> extent map is fixed at init: a returned window keeps it */\n        memset(w, 0, sizeof(*w));\n        w->ext = ext;',
  '        memset(w, 0, sizeof(*w));'),
]

def build(cc, ad, ar, abi, exe):
    cmd = [cc, '-std=gnu11', '-O1', '-pthread', '-w', '-I', abi, '-I', os.path.join(ROOT, 'compositor', 'src'),
           '-I', os.path.join(ROOT, 'gpu-server', 'dmem'), TEST, ad, ar, '-o', exe]
    return subprocess.run(cmd, capture_output=True, text=True)

def run(exe):
    try:
        r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired:
        return 'DEAD(timeout)', ''
    last = (r.stderr.strip().splitlines() or r.stdout.strip().splitlines() or [''])[-1]
    return ('SURVIVED' if r.returncode == 0 else 'DEAD'), last

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--cc', default=os.environ.get('CC', 'cc'))
    ap.add_argument('--abi', default=os.environ.get('LKL_ABI', os.path.join(ROOT, 'build', 'ps5', 'session-inputs', 'abi')))
    a = ap.parse_args()
    src = {AD: open(AD).read(), AR: open(AR).read()}
    bad = 0
    with tempfile.TemporaryDirectory() as tmp:
        b = build(a.cc, AD, AR, a.abi, os.path.join(tmp, 'base'))
        if b.returncode:
            print(b.stderr[-600:]); return 2
        st, msg = run(os.path.join(tmp, 'base'))
        print('baseline:', st, msg)
        if st != 'SURVIVED':
            return 2
        for i, (name, f, old, new) in enumerate(MUTANTS):
            if src[f].count(old) != 1:
                print('mutant %r: pattern not unique/found' % name); return 2
            d = os.path.join(tmp, 'm%d' % i); os.mkdir(d)
            mp = os.path.join(d, os.path.basename(f)); open(mp, 'w').write(src[f].replace(old, new))
            b = build(a.cc, mp if f == AD else AD, mp if f == AR else AR, a.abi, os.path.join(d, 'm'))
            if b.returncode:
                print('BUILD-ERROR %s: %s' % (name, b.stderr[-300:])); bad += 1; continue
            st, msg = run(os.path.join(d, 'm'))
            print('%-9s %s   [%s]' % (st, name, msg[-80:]))
            if st == 'SURVIVED':
                bad += 1
    print('%d mutants, %d survived/errored' % (len(MUTANTS), bad))
    return 1 if bad else 0

sys.exit(main())
