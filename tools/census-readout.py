#!/usr/bin/env python3
"""Read the allocation census out of a PS5 console log (or a host census.log): is the anonymous memory LIVE (a leak with an owner) or freed-but-RETAINED?

  tools/census-readout.py LOG [--top N]

Per sample (every 15 s dump): the process's default-anonymous resident bytes (`host-memory: own-vmmap status=0 ... default_resident=`) against the census
totals (`census: totals heap_live_bytes= map_live_bytes=`: bytes the hooked callers hold right now, by malloc_usable_size and live anonymous mmaps).
  live_share = (heap_live + map_live) / anon_resident
A share near 1 means the regions are live allocations and the top sites below own them; a share near 0 means the SDK allocator keeps freed blocks
(or the memory is not made by hooked callers: libc-internal mappings, the kernel). Prints the growth of live bytes per site between the first and
the last sample, which is the owner list; the vm_map entry census (`vmcensus:` lines) summarised the same way.
Cross-thread frees (`xfree_bytes`: heap blocks freed by another thread than the one that allocated them, census since 2026-11-25): their growth in the
window next to the anonymous growth (xfree_ratio = d_anon / d_xfree), and the sites that free most across threads (`top-xfree`). RETAINED with an
anonymous growth that tracks d_xfree (ratio ~0.3-1.5, steady across samples) points at an allocator that does not reuse cross-thread frees.
Exit 0 when the log holds at least two census samples. Scope: callers of the hooked allocators only (the executable and the census-instrumented Mesa
DSOs); allocations made inside libc/libstdc++ are not attributed (census: totals ... scope=...)."""
import re, sys, argparse
from collections import OrderedDict

ap = argparse.ArgumentParser()
ap.add_argument('log')
ap.add_argument('--top', type=int, default=12)
ap.add_argument('--from', dest='lo', type=int, default=0, help='first census sample of the window (default 0)')
ap.add_argument('--to', dest='hi', type=int, default=-1, help='last census sample of the window (default: the last)')
ap.add_argument('--json', action='store_true', help='print one JSON line {share, d_anon, d_live, sites} after the table')
a = ap.parse_args()

kv = lambda s: {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', s)}
samples = []          # one dict per census dump
cur = None
anon = None           # last own-vmmap default_resident seen before the dump
vm = None
for line in open(a.log, errors='replace'):
    if 'default_resident=' in line and 'own-vmmap status=0' in line:
        anon = kv(line.split('own-vmmap')[1])
        if samples and samples[-1]['anon'] is None:      # the census report precedes the own-vmmap line of the same 15 s sample
            samples[-1]['anon'] = anon
    elif 'census: totals' in line:
        cur = dict(totals=kv(line.split('census: totals')[1].split('scope=')[0]), anon=None, sites={}, xsites={}, vm=None, classes='', line=line.strip()[:0])
        samples.append(cur)
    elif cur is not None and 'census: live-classes' in line:
        cur['classes'] = line.split('live-classes')[1].strip()
    elif cur is not None and 'census: xfree-classes' in line:
        cur['xclasses'] = line.split('xfree-classes')[1].strip()
    elif cur is not None and ('census: top-live' in line or 'census: top-xfree' in line):
        m = re.search(r'kind=(\w+) key=(\d+) live_n=(\d+) live_bytes=(\d+) alloc_n=(\d+) free_n=(\d+)(?: xfree_n=(\d+) xfree_bytes=(\d+))? classes=(\S+) pc0=(\S+) pc1=(\S+) pc2=(\S+)', line)
        if m:
            row = dict(live_n=int(m.group(3)), live_bytes=int(m.group(4)), alloc_n=int(m.group(5)), free_n=int(m.group(6)),
                       xfree_n=int(m.group(7) or 0), xfree_bytes=int(m.group(8) or 0), classes=m.group(9))
            cur['xsites' if 'top-xfree' in line else 'sites'][(m.group(1), m.group(10), m.group(11), m.group(12))] = row
    elif 'vmcensus: entries=' in line:
        vm = kv(line.split('vmcensus:')[1].split('gaps')[0])
        if samples:
            samples[-1]['vm'] = vm

if len(samples) < 2:
    print(f'census-readout: {len(samples)} census sample(s) in {a.log}; need two'); sys.exit(1)

MiB = 1 << 20
print('sample  anon_resident  heap_live  heap_n   map_live  live_share  xfree_total  sites  missed/full/unmatched   vm_entries')
for i, s in enumerate(samples):
    t = s['totals']
    an = (s['anon'] or {}).get('default_resident', 0)
    live = t.get('heap_live_bytes', 0) + t.get('map_live_bytes', 0)
    share = f'{live / an:.2f}' if an else ' n/a'
    print(f'{i:4d}  {an / MiB:10.0f}MiB {t.get("heap_live_bytes", 0) / MiB:8.0f}MiB {t.get("heap_live_n", 0):8d} {t.get("map_live_bytes", 0) / MiB:8.0f}MiB  {share:>9}  '
          f'{t.get("xfree_bytes", 0) / MiB:9.0f}MiB  {t.get("sites", 0):5d}  {t.get("missed_lock", 0)}/{t.get("table_full", 0)}/{t.get("unmatched_free", 0)}   '
          f'{(s["vm"] or {}).get("entries", "-")}')
first, last = samples[a.lo], samples[a.hi]
d_anon = ((last['anon'] or {}).get('default_resident', 0)) - ((first['anon'] or {}).get('default_resident', 0))
d_live = sum(last['totals'].get(k, 0) - first['totals'].get(k, 0) for k in ('heap_live_bytes', 'map_live_bytes'))
share = d_live / d_anon if d_anon > 0 else None
print(f'\ngrowth first -> last: anon_resident {d_anon / MiB:+.0f} MiB, census live {d_live / MiB:+.0f} MiB, share {share if share is None else round(share, 2)}')
d_xfree = last['totals'].get('xfree_bytes', 0) - first['totals'].get('xfree_bytes', 0)
print(f'cross-thread frees in the window: {d_xfree / MiB:+.0f} MiB (xfree_ratio d_anon/d_xfree = {round(d_anon / d_xfree, 2) if d_xfree > 0 else "n/a"})')
if share is None:
    verdict = 'NO GROWTH in the window'
elif share >= 0.7:
    verdict = 'LIVE: the grown regions are held by hooked callers (owners below)'
elif share <= 0.3:
    verdict = 'RETAINED or UNHOOKED: freed blocks stay with the allocator, or the memory is made outside the hooked callers (libc-internal mmaps, kernel)'
else:
    verdict = 'MIXED'
print('CENSUS_VERDICT', verdict)

print(f'\nlive-bytes growth by site, first -> last sample (top {a.top}):')
rows = []
for key, v in last['sites'].items():
    f0 = first['sites'].get(key, dict(live_bytes=0, live_n=0, alloc_n=0, free_n=0))
    rows.append((v['live_bytes'] - f0['live_bytes'], v['live_n'] - f0['live_n'], v['alloc_n'] - f0['alloc_n'], v['free_n'] - f0['free_n'], key, v['classes']))
ranked = sorted(rows, reverse=True)[:a.top]
for db, dn, da, df, key, cls in ranked:
    print(f'  {db / MiB:+9.1f} MiB  live {dn:+8d}  alloc {da:+9d} free {df:+9d}  {key[0]:4s} {key[1]} <- {key[2]} <- {key[3]}  {cls}')
print('\nlast-sample size classes:', last['classes'][:300])
print('cross-thread frees by size class (count/KiB, whole session) first sample:', first.get('xclasses', '-')[:300])
print('                                                               last sample:', last.get('xclasses', '-')[:300])
if last['vm']:
    print('last vm_map entry census:', last['vm'])
print(f'\ncross-thread frees by site, last report interval (top {a.top}): bytes freed by another thread since the previous report')
for key, v in list(last['xsites'].items())[:a.top]:
    print(f'  xfree {v["xfree_bytes"] / MiB:9.1f} MiB total ({v["xfree_n"]} frees)  live {v["live_bytes"] / MiB:+.1f} MiB  {key[0]:4s} {key[1]} <- {key[2]} <- {key[3]}  {v["classes"]}')
if a.json:
    import json
    print(json.dumps(dict(share=share, d_anon=d_anon, d_live=d_live, d_xfree=d_xfree, verdict=verdict.split(':')[0],
                          sites=[dict(live_bytes=r[0], live_n=r[1], alloc=r[2], free=r[3], kind=r[4][0], pcs=list(r[4][1:])) for r in ranked])))
