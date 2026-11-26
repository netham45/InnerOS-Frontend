#!/usr/bin/env python3
"""Diff two blocks of a heapsites dump (run.py --census) and symbolise the call stacks that hold more live bytes in the second one.

  conformance/leakgate/sites_diff.py build/leakgate/NAME.sites [--from 'warm 0'] [--to 'A 20'] [--top 15] [--frames 12]

A block is "== TAG live_entries=N", the module table "M idx base path" and the sites "S bytes count allocs mod:off ...".  Stacks are keyed by
(module path, file offset) so they compare across blocks.  Frames are resolved with addr2line (debug info) and, failing that, the nearest symbol of
the module's symbol table (nm).  Run it where the modules are loadable (the container: same paths).  Each stack is also classified by the first
frame outside libc/libstdc++ allocators and the module that owns most of the stack, which says whether the holder is stock virglrenderer (it is
linked into the leakgate executable: module "(exe)" with a vrend_/virgl_/vkr_ symbol), host Mesa/Zink (libgallium, libEGL) or the RADV model
(libvulkan_radeon)."""
import argparse, bisect, re, subprocess, sys
from collections import defaultdict
from pathlib import Path


def parse(path):
    blocks, cur, mods = {}, None, {}
    for line in Path(path).read_text(errors='replace').splitlines():
        if line.startswith('== '):
            m = re.match(r'== (.*?) live_entries=(\d+)', line)
            cur = {'tag': m.group(1), 'sites': [], 'mods': {}}
            blocks[m.group(1)] = cur
        elif line.startswith('M ') and cur is not None:
            _, idx, base, name = line.split(' ', 3)
            cur['mods'][int(idx)] = name
        elif line.startswith('S ') and cur is not None:
            f = line.split()
            cur['sites'].append((int(f[1]), int(f[2]), int(f[3]), f[4:]))
    return blocks


def key_frames(block, frames):
    out = []
    for fr in frames:
        mi, off = fr.split(':')
        out.append((block['mods'].get(int(mi), '?') if mi != '?' else '?', int(off, 16)))
    return tuple(out)


def aggregate(block):
    agg = defaultdict(lambda: [0, 0])
    for nbytes, cnt, _, frames in block['sites']:
        k = key_frames(block, frames)
        agg[k][0] += nbytes
        agg[k][1] += cnt
    return agg


class Sym:
    def __init__(self):
        self.tables, self.a2l = {}, {}

    def nm(self, mod):
        if mod not in self.tables:
            addrs, names = [], []
            try:
                out = subprocess.run(['nm', '-C', '-n', '--defined-only', mod], capture_output=True, text=True).stdout
                for l in out.splitlines():
                    p = l.split(None, 2)
                    if len(p) == 3 and p[1] in 'tTwWiI':
                        addrs.append(int(p[0], 16)); names.append(p[2])
            except OSError:
                pass
            self.tables[mod] = (addrs, names)
        return self.tables[mod]

    def resolve(self, mod, off):
        if mod in ('?', '(exe)') and not Path(mod).exists():
            mod = str(Path(sys.argv[0]).resolve().parents[2] / 'build/leakgate/leakgate') if mod == '(exe)' else mod
        if not Path(mod).exists():
            return f'{mod}+{off:#x}'
        try:
            out = subprocess.run(['addr2line', '-C', '-f', '-i', '-e', mod, hex(off)], capture_output=True, text=True).stdout.splitlines()
        except OSError:
            out = []
        if len(out) >= 2 and out[0] != '??':
            # pairs of (function, file:line), inlined frames first
            return ' <- '.join(f'{out[i]} ({Path(out[i+1]).name})' for i in range(0, len(out) - 1, 2))
        addrs, names = self.nm(mod)
        i = bisect.bisect_right(addrs, off) - 1
        if i >= 0:
            return f'{names[i]}+{off - addrs[i]:#x}'
        return f'{Path(mod).name}+{off:#x}'


def owner(frames, sym):
    """Which stock component holds this stack: the first frames below the allocator wrappers decide."""
    for mod, off in frames:
        base = Path(mod).name
        if base.startswith(('libc.', 'libm.', 'libstdc++', 'libgcc', 'ld-linux', 'heapsites')):
            continue
        if base in ('(exe)', Path(sys.argv[0]).name) or mod == '(exe)' or base == 'leakgate':
            name = sym.resolve(mod, off)
            tag = 'stock virglrenderer/gpu_host' if re.match(r'(vrend|virgl|vkr|proxy|vtest|util_|tgsi|ureg|ralloc|u_|pipe_|hash_table|list_|rzalloc|gpu_|server)', name) else 'executable'
            return tag + f' [{name.split("+")[0]}]'
        if 'libvulkan_radeon' in base:
            return 'RADV host model'
        if 'libgallium' in base or 'libEGL' in base or 'libGL' in base:
            return 'host Mesa/Zink'
        return base
    return 'libc only'


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('dump')
    ap.add_argument('--from', dest='a', default='warm 0')
    ap.add_argument('--to', dest='b')
    ap.add_argument('--top', type=int, default=15)
    ap.add_argument('--frames', type=int, default=12)
    ap.add_argument('--list', action='store_true')
    a = ap.parse_args()
    blocks = parse(a.dump)
    if a.list or not a.b:
        print('\n'.join(blocks))
        if not a.b:
            return
    A, B = blocks[a.a], blocks[a.b]
    ag, bg = aggregate(A), aggregate(B)
    grow = []
    for k, (nb, nc) in bg.items():
        ob, oc = ag.get(k, (0, 0))
        if nb - ob > 0:
            grow.append((nb - ob, nc - oc, k))
    grow.sort(reverse=True)
    tot_a = sum(v[0] for v in ag.values())
    tot_b = sum(v[0] for v in bg.values())
    print(f'live bytes by census: {a.a}: {tot_a}  {a.b}: {tot_b}  delta {tot_b - tot_a:+d}; stacks that grew: {len(grow)}, sum of growth {sum(g[0] for g in grow)}')
    sym = Sym()
    by_owner = defaultdict(int)
    for g in grow:
        by_owner[owner(g[2], sym)] += g[0]
    print('growth by holder:')
    for k, v in sorted(by_owner.items(), key=lambda x: -x[1])[:12]:
        print(f'  {v:>12d}  {k}')
    for n, (dbytes, dcount, k) in enumerate(grow[:a.top]):
        print(f'\n#{n + 1}: +{dbytes} bytes, +{dcount} live allocations   holder: {owner(k, sym)}')
        for mod, off in k[:a.frames]:
            print(f'    {Path(mod).name}  {sym.resolve(mod, off)}')


if __name__ == '__main__':
    main()
