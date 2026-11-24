#!/usr/bin/env python3
"""Reads the `gpud pmem ...` lines of a console log (9530 stream, flight.bin decode, or a host gpud log) built with --pmem-stats.

  tools/pmem-readout.py LOG [--csv]

One row per 15 s report: time (the log's `[N ms]` stamp when there is one), vm_map entries, anonymous regions <= 256 KiB (the never-returned class of
R43t), and for the request-buffer and transfer-scratch sites the operations so far, the heap allocations so far and the live bytes. The verdict line says
whether the small-region count grew while the per-operation sites kept counting (growth with flat heap_allocs means the old culprit is NOT the owner and the
`radv` line (BO churn, grants) is next), and whether, in the last report, every site has heap_allocs == heap_frees and live_bytes == 0 (only true after the
last client left: the `final` block).  Exit 0 always; it reports, it does not judge a run."""
import re
import sys

SITES = ('vtest-payload', 'vrend-upload-temp', 'vrend-readback-temp', 'vrend-gettex-temp', 'vrend-copy-temp')


def fields(text):
    return {k: int(v) for k, v in re.findall(r'(\w+)=(-?\d+)', text)}


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    csv = '--csv' in sys.argv
    rows, cur, stamp, final = [], {}, None, False
    for line in open(sys.argv[1], errors='replace'):
        if 'gpud stderr: gpud pmem' in line:      # the host harness logs every stderr line twice; the console logs each report once
            continue
        m = re.match(r'\[(\d+) ms\]', line)
        if m:
            stamp = int(m.group(1))
        if 'gpud pmem final' in line:
            final = True
            continue
        m = re.search(r'gpud pmem site=(\S+) (.*)', line)
        if m:
            cur[m.group(1)] = fields(m.group(2))
            continue
        m = re.search(r'gpud pmem (radv|budget) (.*)', line)
        if m:
            cur[m.group(1)] = fields(m.group(2))
            continue
        m = re.search(r'gpud pmem vm_map (.*)', line)
        if m:
            cur['vm_map'] = fields(m.group(1))
            rows.append((stamp, final, dict(cur)))      # vm_map closes a report
            cur = {}
    if not rows:
        sys.exit('no gpud pmem lines (not a --pmem-stats build, or the wrong log)')
    head = ['ms', 'entries', 'anon_le256k', 'anon_le256k_MiB'] + [f'{s}:ops/heap_allocs/live' for s in SITES[:2]] + ['radv bo_live', 'radv grants/skipped']
    print(','.join(head) if csv else '  '.join(head))
    for stamp, final, r in rows:
        v = r.get('vm_map', {})
        out = [stamp if stamp is not None else '-', v.get('entries', '-'), v.get('anon_le256k', '-'), (v.get('anon_le256k_bytes', 0) >> 20)]
        for s in SITES[:2]:
            c = r.get(s, {})
            out.append(f"{c.get('ops', 0)}/{c.get('heap_allocs', 0)}/{c.get('live_bytes', 0)}")
        rd = r.get('radv', {})
        out += [rd.get('bo_live', '-'), f"{rd.get('gpu_grants', '-')}/{rd.get('gpu_grants_skipped', '-')}"]
        print((',' if csv else '  ').join(str(x) for x in out) + ('  FINAL' if final else ''))
    first, last = rows[0][2], rows[-1][2]
    grew = last.get('vm_map', {}).get('anon_le256k', 0) - first.get('vm_map', {}).get('anon_le256k', 0)
    ops = sum(last.get(s, {}).get('ops', 0) - first.get(s, {}).get('ops', 0) for s in SITES)
    heap = sum(last.get(s, {}).get('heap_allocs', 0) - first.get(s, {}).get('heap_allocs', 0) for s in SITES)
    print(f'verdict: anon_le256k {first.get("vm_map", {}).get("anon_le256k", 0)} -> {last.get("vm_map", {}).get("anon_le256k", 0)} ({grew:+d}) '
          f'while the pooled sites did {ops} operations with {heap} heap allocations')
    if grew > 100 and heap * 100 <= ops:
        print('  -> the map grew with the pooled sites flat: their old allocations are not (or not the only) owner; read the radv line and the budget line next')
    elif grew <= 100 and ops > 1000:
        print('  -> the small-region count stayed flat while the pooled sites ran')
    if rows[-1][1]:
        bad = [s for s in SITES if rows[-1][2].get(s, {}).get('heap_allocs') != rows[-1][2].get(s, {}).get('heap_frees') or rows[-1][2].get(s, {}).get('live_bytes')]
        print('  final: ' + ('every site returned everything (heap_allocs == heap_frees, live_bytes == 0)' if not bad else 'NOT returned: ' + ', '.join(bad)))


if __name__ == '__main__':
    main()
