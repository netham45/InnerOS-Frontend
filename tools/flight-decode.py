#!/usr/bin/env python3
"""Decode a ps5log flight recorder file (common/ps5log/flight.c): prints the surviving log lines in order, then the fatal slots.
usage: flight-decode.py FILE [--tail N] [--stats]
The ring is overwritten in place, so the file holds the newest ~16 MiB of every line the compositor/GPU host emitted (also across runs: 'flight: run N
starts' marks each start).  A line is only trusted if its record CRC matches; torn or overwritten records are skipped and a 'gap' line reports a
jump in the record sequence."""
import struct, sys, zlib

HEADER = 4096
REC = 12
MAGIC_REC, MAGIC_PAD, MAGIC_FATAL = 0xF17E, 0xF17F, 0xF17D


def records(buf, start, end, magics, maxlen):
    out = []
    pos = start
    marker = struct.pack('<H', 0xF17E)
    while True:
        # find the next candidate: any of the magics (low byte 0x7E/0x7F/0x7D)
        nxt = len(buf)
        for m in magics:
            i = buf.find(struct.pack('<H', m), pos, end)
            if i != -1 and i < nxt:
                nxt = i
        if nxt >= end - REC:
            break
        magic, ln, seq, crc = struct.unpack_from('<HHII', buf, nxt)
        if ln <= maxlen and nxt + REC + ln <= end and zlib.crc32(buf[nxt + 2:nxt + 8] + buf[nxt + REC:nxt + REC + ln]) & 0xffffffff == crc:
            out.append((seq, magic, nxt, bytes(buf[nxt + REC:nxt + REC + ln])))
            pos = nxt + REC + ln
        else:
            pos = nxt + 1
    return out


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    if not args:
        raise SystemExit(__doc__)
    tail = None
    if '--tail' in sys.argv:
        tail = int(sys.argv[sys.argv.index('--tail') + 1])
        args = [a for a in args if a != str(tail)]
    buf = open(args[0], 'rb').read()
    if buf[:8] != b'PS5FLT01':
        raise SystemExit('not a flight recorder file')
    hdr_bytes, ring, fslots, fslot_bytes, next_seq, _ = struct.unpack_from('<IIIIII', buf, 8)
    write_off, dropped, start_mono, start_wall, runs, last_sync = struct.unpack_from('<QQQQQQ', buf, 32)
    ring_end = hdr_bytes + ring
    recs = records(buf, hdr_bytes, ring_end, (MAGIC_REC, MAGIC_PAD), 4096)
    recs.sort(key=lambda r: r[0])           # the sequence only grows (32-bit; a wrap needs 4e9 records)
    shown = recs
    if tail:
        keep = [r for r in recs if r[1] == MAGIC_REC][-tail:]
        shown = [r for r in recs if keep and r[0] >= keep[0][0]]
    prev = None
    for seq, magic, _, payload in shown:
        if prev is not None and seq != prev + 1:
            print('--- gap: records %d..%d lost (overwritten or never written) ---' % (prev + 1, seq - 1))
        prev = seq
        if magic == MAGIC_REC:
            sys.stdout.write(payload.decode('utf-8', errors='replace'))
    fatals = records(buf, ring_end, len(buf), (MAGIC_FATAL,), fslot_bytes)
    if fatals:
        print('=== fatal-path writes (signal handler / watchdog), newest last ===')
        items = []
        for seq, _, _, payload in fatals:
            ms, run = struct.unpack_from('<QQ', payload, 0)
            items.append((run, ms, payload[16:].decode('utf-8', errors='replace')))
        for run, ms, text in sorted(items):
            print('[run %d, %d ms] %s' % (run, ms, text.rstrip('\n')))
    if '--stats' in sys.argv:
        print('=== stats: ring %d bytes, %d valid records, write_off %d, next_seq %d, dropped lines %d, run %d, last sync at %d ms ===' %
              (ring, len(recs), write_off, next_seq, dropped, runs, last_sync), file=sys.stderr)


main()
