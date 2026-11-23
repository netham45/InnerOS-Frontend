#!/usr/bin/env python3
"""compare.py DIRECT_DIR GPUD_DIR [--depth N] [--list]: per-group counts and the failures that are ours.

A case that passes directly (Pass / QualityWarning / CompatibilityWarning / NotSupported) but does not through gpud is ours;
a case failing in both is the host renderer's (lavapipe/Zink) and is only counted.  Groups are the first N dot-separated name
components (default 4).  --list prints every ours-only case with its gpud detail."""
import argparse, collections
from pathlib import Path

OK = {'Pass', 'QualityWarning', 'CompatibilityWarning', 'NotSupported', 'Waiver'}


def load(d):
    r = {}
    tsv, jl = Path(d) / 'results.tsv', Path(d) / 'results.jsonl'
    if tsv.exists():
        for line in tsv.read_text().split('\n'):
            if line:
                c, s, *det = line.split('\t')
                r[c] = (s, det[0] if det else '')
    else:                                   # a run still in progress / interrupted
        import json
        for line in jl.read_text().split('\n'):
            if line:
                c, s, det = json.loads(line)
                r[c] = (s, det)
    return r


ap = argparse.ArgumentParser()
ap.add_argument('direct'); ap.add_argument('gpud')
ap.add_argument('--depth', type=int, default=4); ap.add_argument('--list', action='store_true')
a = ap.parse_args()
d, g = load(a.direct), load(a.gpud)
groups = collections.defaultdict(lambda: collections.Counter())
ours = []
for c in sorted(set(d) | set(g)):
    ds, gs = d.get(c, ('Missing', ''))[0], g.get(c, ('Missing', ''))
    gst = gs[0] if isinstance(gs, tuple) else gs
    key = '.'.join(c.split('.')[:a.depth])
    groups[key]['n'] += 1
    groups[key]['direct_ok'] += ds in OK
    groups[key]['gpud_ok'] += gst in OK
    if ds in OK and gst not in OK:
        groups[key]['ours'] += 1
        ours.append((c, gst, g.get(c, ('', ''))[1]))
    elif ds not in OK and gst not in OK:
        groups[key]['host_fail'] += 1
tot = collections.Counter()
for k in sorted(groups):
    v = groups[k]
    tot.update(v)
    print(f"{k:70s} n={v['n']:5d} direct_ok={v['direct_ok']:5d} gpud_ok={v['gpud_ok']:5d} ours={v['ours']:4d} host_fail={v['host_fail']:4d}")
print(f"TOTAL n={tot['n']} direct_ok={tot['direct_ok']} gpud_ok={tot['gpud_ok']} ours-only-failures={tot['ours']} both-fail={tot['host_fail']}")
if a.list:
    for c, s, det in ours:
        print(f'OURS {c}\t{s}\t{det}')
