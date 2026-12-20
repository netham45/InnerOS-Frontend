#!/usr/bin/env python3
"""Read the Venus ring PC sampler out of a console log: which function, inside which Vulkan command, the ring threads spend their in-batch time.

  tools/venus-pc-readout.py LOG --symbols DIR [--ops vn_protocol_renderer_defines.h] [--top N] [--ring-class compile|main|all] [--from-ms MS] [--to-ms MS]

The sampler (gpu-server/core/venus_pc_profile.h, always on) signals a ring thread inside a batch about 125 times a second over all rings and logs, every 10 s, the
most frequent (ring thread, Vulkan command, leaf PC) bins:
  gpud venus pc tid=<bsd tid> ctx=<ctx> ring=<id> op=<VK_COMMAND_TYPE> n=<samples> pc=<module>+0x<offset> sym=<dladdr symbol or -> example_frames=<caller>,<caller> ...
`module+offset` is the offset in the module's own image (the same address `nm` prints for a shared object or a PIE executable), so DIR holds the unstripped
modules of the build that ran (libvulkan.so.1, libgallium-*.so, ps5wl-compositor.elf, ... named as in the log) and the offsets resolve with nm -C.  A leaf in
libkernel is a wait: its sample is attributed to the first frame outside libkernel (the `outer=` field: the code that called the lock or wait; logs from before it existed fall back to the first example frame), which is where the thread blocked.
Output: samples per Vulkan command, then per command the hottest functions (and, for a wait, who waited), then the hottest functions overall.  --ring-class
selects the 16 KiB compile rings (their ring id is in the `gpud venus sched role=ring ... cap=16384` lines) or the main 128 KiB ring; without those lines every ring counts.
Exit 0 when the log holds at least one sampler line."""
import argparse
import bisect
import collections
import os
import re
import subprocess
import sys

PC_LINE = re.compile(r'\[(\d+) ms\].*gpud venus pc tid=(\d+) ctx=(\d+) ring=([0-9a-f]+) op=(\d+) n=(\d+) pc=(\S+) sym=(\S+) example_frames=(\S+?),(\S+?) (?:.*? outer=(\S+))?')
SCHED = re.compile(r'gpud venus sched role=ring tid=\d+ ctx=(\d+) ring=([0-9a-f]+) cap=(\d+)')
BETWEEN = 0xffffffff   # VENUS_PC_OP_BETWEEN (venus_metrics.h, vkr 0166): the ring thread in a batch but not in a command: the batch copy, the head publication, the batch end
BETWEEN_NAME = 'between commands (batch copy, head publish, batch end)'
LOC = re.compile(r'^(.+)\+0x([0-9a-fA-F]+)$')
MODULE_LINE = re.compile(r'census: module name=(\S+) base=0x[0-9a-f]+ end=0x[0-9a-f]+ build_id=([0-9a-f]+|-)')


def file_build_id(path):
    """The GNU build id of an ELF file ('' when it has none or readelf is missing)."""
    try:
        out = subprocess.run(['readelf', '-n', path], capture_output=True, text=True, errors='replace').stdout
    except OSError:
        return ''
    m = re.search(r'Build ID: *([0-9a-f]+)', out)
    return m.group(1) if m else ''


def check_build_ids(symbols, used_ids):
    """Lines naming every module whose symbols are not the build that ran (empty when they all match or the log carries no ids).  A readout against the wrong release's
    unstripped objects names plausible functions: pf189's symbols on a pf184 run put a descriptor update in vkr_context_create_resource."""
    lines, unchecked = [], set()
    for (name, ran), n in sorted(used_ids.items(), key=lambda kv: -kv[1]):
        path = os.path.join(symbols.directory, name) if symbols.directory else ''
        if not ran:
            unchecked.add(name)
        elif path and os.path.exists(path):
            have = file_build_id(path)
            if have and have != ran:
                lines.append(f'BUILD MISMATCH {name}: the log ran build id {ran}, the symbols file is {have} ({n} samples)')
    if unchecked and not lines:
        print('note: the log names no build id for ' + ', '.join(sorted(unchecked)) + ' (runs before the `census: module` lines): the symbols are not verified', file=sys.stderr)
    return lines


class Module:
    """The function symbols of one module, sorted by address."""

    def __init__(self, path):
        self.addrs, self.names = [], []
        if not path:
            return
        out = subprocess.run(['nm', '-C', '-n', '--defined-only', path], capture_output=True, text=True, errors='replace').stdout
        for line in out.splitlines():
            parts = line.split(' ', 2)
            if len(parts) == 3 and parts[1] in 'TtWwiI':
                self.addrs.append(int(parts[0], 16))
                self.names.append(parts[2])

    def lookup(self, offset):
        i = bisect.bisect_right(self.addrs, offset) - 1
        if i < 0:
            return None
        # A symbol is trusted for 1 MiB after its start; beyond it the address is in an unnamed region.
        return self.names[i] if offset - self.addrs[i] < (1 << 20) else None


class Symbols:
    def __init__(self, directory):
        self.directory, self.cache = directory, {}

    def module(self, name):
        if name not in self.cache:
            path = os.path.join(self.directory, name) if self.directory else None
            self.cache[name] = Module(path if path and os.path.exists(path) else None)
        return self.cache[name]

    def resolve(self, loc):
        """module+0xoff -> 'function [module]' (or the location itself when nothing resolves)."""
        m = LOC.match(loc)
        if not m:
            return loc
        name, off = m.group(1), int(m.group(2), 16)
        fn = self.module(name).lookup(off)
        return f'{fn} [{name}]' if fn else loc


def read_ops(path):
    ops = {}
    if path:
        for name, num in re.findall(r'VK_COMMAND_TYPE_(\w+?)_EXT\s*=\s*(\d+)', open(path, errors='replace').read()):
            ops[int(num)] = name
    return ops


def is_wait(loc):
    return loc.startswith(('libkernel', 'libthr', 'libc.so', 'libc.'))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('log')
    ap.add_argument('--symbols', default='')
    ap.add_argument('--ops', default='', help='vn_protocol_renderer_defines.h, for the command names')
    ap.add_argument('--top', type=int, default=10)
    ap.add_argument('--ring-class', choices=('compile', 'main', 'all'), default='all')
    ap.add_argument('--from-ms', type=int, default=0)
    ap.add_argument('--to-ms', type=int, default=1 << 62)
    ap.add_argument('--force', action='store_true', help='read the samples against symbols whose build id differs from the one the log names')
    a = ap.parse_args()

    symbols, ops = Symbols(a.symbols), read_ops(a.ops)
    caps = {}
    samples = []
    cur_ids = {}                     # module name -> build id of the last `census: module` line seen (the run that logged the samples after it)
    for line in open(a.log, errors='replace'):
        s = SCHED.search(line)
        if s:
            caps[(int(s.group(1)), s.group(2))] = int(s.group(3))
            continue
        mod = MODULE_LINE.search(line)
        if mod:
            cur_ids[mod.group(1)] = None if mod.group(2) == '-' else mod.group(2)
            continue
        m = PC_LINE.search(line)
        if m and a.from_ms <= int(m.group(1)) <= a.to_ms:
            samples.append((m, dict(cur_ids)))
    if not samples:
        print('no `gpud venus pc` lines in the window')
        return 1

    per_op = collections.defaultdict(lambda: collections.Counter())
    overall = collections.Counter()
    total = used = 0
    used_ids = collections.Counter()
    for m, ids in samples:
        n = int(m.group(6))
        total += n
        cap = caps.get((int(m.group(3)), m.group(4)))
        if (a.ring_class == 'compile' and (cap is None or cap >= 65536)) or (a.ring_class == 'main' and (cap is None or cap < 65536)):
            continue
        used += n
        op = int(m.group(5))
        leaf = m.group(7)
        where = symbols.resolve(leaf)
        outer = m.group(11) if m.group(11) and m.group(11) != '-' else m.group(9)   # the caller of libkernel's lock or wait code when the log names it (outer=), else the first frame
        if is_wait(leaf):
            where = 'WAIT in ' + symbols.resolve(outer) + f' (via {leaf})'
        per_op[op][where] += n
        overall[where] += n
        for loc in ((outer,) if is_wait(leaf) else (leaf,)):
            lm = LOC.match(loc)
            if lm:
                used_ids[(lm.group(1), ids.get(lm.group(1)))] += n

    mismatch = check_build_ids(symbols, used_ids)
    if mismatch:
        for line in mismatch:
            print(line, file=sys.stderr)
        if not a.force:
            print('refusing to attribute samples to the wrong build (--force prints them anyway)', file=sys.stderr)
            return 2
    print(f'{len(samples)} bins, {total} samples in the log window, {used} in the selected rings ({a.ring_class})')
    if not used:
        return 1
    name = lambda op: BETWEEN_NAME if op == BETWEEN else ops.get(op, f'op{op}')
    for op, counter in sorted(per_op.items(), key=lambda kv: -sum(kv[1].values())):
        sub = sum(counter.values())
        print(f'\n{name(op)} ({op}): {sub} samples = {100 * sub / used:.1f}%')
        for where, n in counter.most_common(a.top):
            print(f'  {n:6d} {100 * n / sub:5.1f}%  {where}')
    print('\nhottest functions overall:')
    for where, n in overall.most_common(a.top * 2):
        print(f'  {n:6d} {100 * n / used:5.1f}%  {where}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
