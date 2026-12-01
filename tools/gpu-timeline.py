#!/usr/bin/env python3
"""Merge PS5 CPU scopes and Mesa u_trace GPU timestamps as Chrome Trace Events."""

import argparse
from collections import defaultdict
from decimal import Decimal
import json
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory
import zlib

CATEGORIES = {'S': 'gpud', 'R': 'virglrenderer', 'G': 'OpenGL/EGL',
              'A': 'Vulkan API', 'V': 'Zink waits/transfers'}
IOCTL = re.compile(r'([0-9]+\.[0-9]+) ioctl\([^,]+,\s*(DRM_IOCTL_\w+).*?\s<([0-9]+\.[0-9]+)>$')


ARTIFACT = re.compile(r'gpu timeline artifact id=(\S+) kind=(cpu|gpu) (.+)$')
ARTIFACT_SUBSTRING = b'gpu timeline artifact '.hex()
ARTIFACT_LIMIT = 64 * 1024 * 1024


def extract_ack(path, capture_id, out):
    state = {}
    done = set()
    with path.open(errors='replace') as stream:
        for line in stream:
            if ' PHASE3_ACK sys-buf ' in line:
                encoded = line.rsplit(None, 1)[-1]
                if ARTIFACT_SUBSTRING not in encoded:
                    continue
                line = bytes.fromhex(encoded).decode(errors='replace')
            for native in line.splitlines():
                match = ARTIFACT.search(native)
                if not match or match[1] != capture_id or match[2] in done:
                    continue
                kind, record = match.group(2, 3)
                if record.startswith('error='):
                    raise ValueError(f'{kind} artifact: {record}')
                fields = record.split()
                if fields[0] == 'begin':
                    max_bytes = int(fields[1].removeprefix('bytes='))
                    if not 0 < max_bytes <= ARTIFACT_LIMIT:
                        raise ValueError(f'invalid {kind} artifact size')
                    if kind not in state:
                        state[kind] = (max_bytes, 0, zlib.decompressobj(), bytearray())
                elif kind not in state:
                    raise ValueError(f'missing {kind} artifact begin')
                elif fields[0] == 'chunk':
                    max_bytes, next_seq, decoder, output = state[kind]
                    seq = int(fields[1].removeprefix('seq='))
                    if seq < next_seq:
                        continue      # Existing collector may reconnect and replay the ring.
                    if seq != next_seq:
                        raise ValueError(f'{kind} artifact missing chunk {next_seq}')
                    chunk = bytes.fromhex(fields[2].removeprefix('data='))
                    if not 0 < len(chunk) <= 224:
                        raise ValueError(f'invalid {kind} artifact chunk size')
                    output.extend(decoder.decompress(chunk, max_bytes - len(output) + 1))
                    if len(output) > max_bytes or decoder.unused_data or decoder.unconsumed_tail:
                        raise ValueError(f'{kind} artifact exceeds declared size')
                    state[kind] = (max_bytes, next_seq + 1, decoder, output)
                elif fields[0] == 'end':
                    size, chunks, decoder, output = state.pop(kind)
                    expected_chunks = int(fields[1].removeprefix('chunks='))
                    crc = int(fields[2].removeprefix('crc32='), 16)
                    if chunks != expected_chunks or not decoder.eof or len(output) != size or zlib.crc32(output) != crc:
                        raise ValueError(f'{kind} artifact length, count or checksum mismatch')
                    (out / kind).write_bytes(output)
                    done.add(kind)
                else:
                    raise ValueError(f'unrecognized {kind} artifact record')
            if done == {'cpu', 'gpu'}:
                return out / 'cpu', out / 'gpu'
    raise ValueError(f'capture {capture_id} missing completed artifacts: {", ".join(sorted({"cpu", "gpu"} - done))}')


def cpu_trace(path):
    with path.open() as stream:
        tag, lo, gpu_ns, hi, expected, dropped = stream.readline().split()
        if tag != 'P5TL1':
            raise ValueError('not a P5TL1 CPU trace')
        rows = []
        incomplete = 0
        for line in stream:
            start, end, native_tid, kind, ctx, arg, name = line.rstrip('\n').split('\t', 6)
            start, end, native_tid, ctx, arg = map(int, (start, end, native_tid, ctx, arg))
            if end and end >= start:
                rows.append((start, end, native_tid, kind, ctx, arg, name))
            elif not end:
                incomplete += 1
            else:
                raise ValueError('CPU trace contains a backwards scope')
    if len(rows) + incomplete != int(expected) or not rows:
        raise ValueError('CPU trace missing rows or empty')
    lo, gpu_ns, hi = map(int, (lo, gpu_ns, hi))
    if not 0 < lo <= hi or not gpu_ns:
        raise ValueError('GPU clock calibration missing; refusing to align clocks')
    return rows, (lo, gpu_ns, hi), (incomplete, int(dropped))


def gpu_frames(path):
    """Accept live files only at a flushed, complete Mesa frame boundary."""
    text = path.read_text().strip()
    if not text.startswith('['):
        raise ValueError('Mesa JSON root is not an array')
    live = not text.endswith(']')
    frames = json.loads(text + (']' if live else ''))
    if not frames:
        raise ValueError('Mesa u_trace emitted no frames')
    return frames, live


def gpu_ranges(frames):
    for frame in frames:
        for batch in frame['batches']:
            # GPU execution ranges are nested within each submitted batch.
            pending = defaultdict(list)
            for row in batch['events']:
                name = row['event']
                ns = int(row['time_ns'])
                if name.startswith('radv_begin_'):
                    pending[name[len('radv_begin_'):]].append((ns, row['params']))
                elif name.startswith('radv_end_'):
                    name = name[len('radv_end_'):]
                    if pending[name]:
                        start, params = pending[name].pop()
                        if start and start <= ns:
                            yield start, ns, name, params


def trace_events(cpu, gpu, tsc_khz, kwin=None):
    rows, (lo, gpu_ns, hi), (incomplete, dropped) = cpu
    base = min(r[0] for r in rows)
    cpu_max = max(r[1] for r in rows)
    freq = 1000 / tsc_khz
    tids = {tid: i for i, tid in enumerate(sorted({row[2] for row in rows}), 1)}
    mid = lo + (hi - lo) / 2
    events = []

    def meta(pid, tid, kind, name):
        events.append(dict(ph='M', pid=pid, tid=tid, name=kind, args={'name': name}))

    def event(pid, tid, ts, dur, cat, name, args):
        events.append(dict(ph='X', pid=pid, tid=tid, ts=round(ts, 3), dur=round(dur, 3),
                           cat=cat, name=name, args=args))

    meta(1, 0, 'process_name', 'PS5 gpud/Zink CPU')
    meta(2, 0, 'process_name', 'PS5 RADV GPU (Mesa u_trace)')
    meta(2, 1, 'thread_name', 'Graphics queue')
    for raw, tid in tids.items():
        meta(1, tid, 'thread_name', f'PS5 thread 0x{raw:x}')
    for start, end, tid, kind, ctx, arg, name in rows:
        event(1, tids[tid], (start - base) * freq, (end - start) * freq,
              CATEGORIES[kind], name, dict(ctx=ctx, arg=arg))

    offset = (mid - base) * freq
    gpu_count = 0
    for start, end, name, params in gpu_ranges(gpu):
        event(2, 1, offset + (start - gpu_ns) / 1000, (end - start) / 1000,
              'RADV GPU', name, params)
        gpu_count += 1
    if not gpu_count:
        raise ValueError('Mesa u_trace contains no complete nonzero GPU timestamp ranges')

    if kwin:
        lines, wall, tsc = kwin
        meta(3, 0, 'process_name', 'KWin guest ioctl (strace)')
        for line in lines:
            if match := IOCTL.search(line):
                ns = int(Decimal(match[1]) * 1_000_000_000)
                delta_us = (ns - wall) / 1000
                ts = (tsc - base) * freq + delta_us
                if 0 <= ts <= (cpu_max - base) * freq:
                    event(3, 1, ts, float(Decimal(match[3]) * 1_000_000),
                          'KWin', match[2], {})

    events.append(dict(ph='i', s='t', pid=2, tid=1, ts=round(offset, 3),
                       name='GPU/CPU clock calibration', cat='clock',
                       args={'uncertainty_us': round((hi - lo) * freq / 2, 3),
                             'cpu_dropped': dropped, 'cpu_open_scopes': incomplete}))
    return dict(traceEvents=sorted(events, key=lambda e: e.get('ts', float('-inf'))), displayTimeUnit='ms')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('cpu', type=Path, nargs='?')
    parser.add_argument('gpu', type=Path, nargs='?')
    parser.add_argument('--ack', type=Path, help='extract the two native trace files from an existing ACK capture')
    parser.add_argument('--capture-id', help='artifact id (reported as epoch.pid in the ACK capture)')
    parser.add_argument('--tsc-khz', type=int, required=True)
    parser.add_argument('--kwin', type=Path, help='optional KWin strace -ttt -T -e ioctl capture')
    parser.add_argument('--guest-wall-ns', type=int, help='guest wall nanoseconds at the TSC sample')
    parser.add_argument('--guest-tsc', type=int, help='same raw TSC at that wall-time sample')
    args = parser.parse_args()
    if args.tsc_khz <= 0 or (args.kwin and (args.guest_wall_ns is None or args.guest_tsc is None)):
        parser.error('positive --tsc-khz required; --kwin also needs both guest clock values')
    if (args.ack and (not args.capture_id or args.cpu or args.gpu)) or (
            not args.ack and (args.capture_id or not args.cpu or not args.gpu)):
        parser.error('supply both CPU/GPU paths, or --ack and --capture-id')
    try:
        with TemporaryDirectory() as tmp:
            pair = extract_ack(args.ack, args.capture_id, Path(tmp)) if args.ack else (args.cpu, args.gpu)
            cpu = cpu_trace(pair[0])
            gpu, live = gpu_frames(pair[1])
        kwin = (args.kwin.read_text().splitlines(), args.guest_wall_ns, args.guest_tsc) if args.kwin else None
        data = trace_events(cpu, gpu, args.tsc_khz, kwin)
    except (OSError, ValueError, KeyError, IndexError, zlib.error) as error:
        parser.exit(1, f'gpu timeline: {error}\n')
    if live:
        print('gpu timeline: decoded flushed GPU frames before process exit', file=sys.stderr)
    if any(cpu[2]):
        print(f'gpu timeline: CPU open={cpu[2][0]}, dropped={cpu[2][1]}', file=sys.stderr)
    json.dump(data, sys.stdout, allow_nan=False, separators=(',', ':'))
    sys.stdout.write('\n')


if __name__ == '__main__':
    main()
