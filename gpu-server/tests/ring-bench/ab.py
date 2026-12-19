#!/usr/bin/env python3
"""A/B runner for venus-ring-bench: every variant of the two per-batch switches (lazy ring-head publication, in-place decode) at each guest pace, interleaved,
`--runs` times each; prints the median of every figure.  The ring's load is its batches' wall time (busy_*: the ring thread also polls, so its CPU time says nothing).

  ab.py ./venus-ring-bench --work 0,300,600,1500 --runs 5 --consumer-cpu 2 --producer-cpu 4 [--seconds 3] [--native] [--variants base,lazy,inplace,both]

A variant is a set of PS5WL_VENUS_LAZY_HEAD / PS5WL_VENUS_RING_INPLACE values: base = lazy head off, in place off (the ring before 0167), lazy = head on (the default),
inplace = in place only, both = head and in place.
Guest stalls are the producer's waits for ring space (count, total ms, worst one); sync_* is the producer's wait for the ring to catch up (vn_ring_wait_all), every 1000 commands."""
import argparse
import os
import re
import statistics
import subprocess
import sys

VARIANTS = {'base': {'PS5WL_VENUS_LAZY_HEAD': '0'},
            'lazy': {},
            'inplace': {'PS5WL_VENUS_LAZY_HEAD': '0', 'PS5WL_VENUS_RING_INPLACE': '1'},
            'both': {'PS5WL_VENUS_RING_INPLACE': '1'}}
KEYS = ['cmds_per_s', 'cmds_per_batch', 'busy_ns_per_cmd', 'busy_pct', 'guest_submit_ns', 'stalls', 'stall_ms', 'stall_max_us', 'sync_p50_us', 'sync_p99_us', 'sync_max_us']


def run(binary, env, seconds, work, consumer, producer, sync):
    e = dict(os.environ, **env)
    p = subprocess.run([binary, str(seconds), str(work), str(consumer), str(producer), str(sync)], capture_output=True, text=True, env=e, timeout=seconds * 20 + 60)
    out = {}
    for line in p.stdout.splitlines():
        if line.startswith('RESULT '):
            out = {k: float(v) for k, v in re.findall(r'(\w+)=([-0-9.]+)', line)}
    batches = re.search(r'batch_wall=(\d+)/(\d+)/', p.stderr)
    if not out or not batches:
        sys.exit(f'no result from {binary}: rc={p.returncode}\n{p.stdout[-400:]}\n{p.stderr[-800:]}')
    out['cmds_per_batch'] = out['cmds'] / max(1., float(batches.group(1)))
    out['busy_ns_per_cmd'] = float(batches.group(2)) * 1000 / out['cmds']
    out['busy_pct'] = float(batches.group(2)) / 1e4 / (out['cmds'] / out['cmds_per_s'])
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('binary')
    ap.add_argument('--work', default='0,300,600,1500')
    ap.add_argument('--runs', type=int, default=5)
    ap.add_argument('--seconds', type=float, default=3)
    ap.add_argument('--consumer-cpu', type=int, default=-1)
    ap.add_argument('--producer-cpu', type=int, default=-1)
    ap.add_argument('--sync-every', type=int, default=1000)
    ap.add_argument('--variants', default='base,lazy,inplace,both')
    ap.add_argument('--native', action='store_true', help='spin the fake driver calls (1800/70/60 ns for reset/alloc/update)')
    a = ap.parse_args()
    names = a.variants.split(',')
    for work in (int(w) for w in a.work.split(',')):
        res = {n: [] for n in names}
        for _ in range(a.runs):
            for n in names:
                env = dict(VARIANTS[n])
                if a.native:
                    env['NATIVE'] = '1'
                res[n].append(run(a.binary, env, a.seconds, work, a.consumer_cpu, a.producer_cpu, a.sync_every))
        print(f'\nguest work {work} ns a command, median of {a.runs}:')
        print(f'  {"variant":8s} ' + ' '.join(f'{k:>16s}' for k in KEYS))
        for n in names:
            print(f'  {n:8s} ' + ' '.join(f'{statistics.median(r[k] for r in res[n]):16.2f}' for k in KEYS))


if __name__ == '__main__':
    main()
