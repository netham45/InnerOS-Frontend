#!/usr/bin/env python3
"""Pull the wakecheck per-iteration records from both processes and report counts and latency distributions.

usage: report.py pull HOST OUTDIR     # waiter dump port 9543, sender dump port 9544 (blocking connect, bounded retries)
       report.py analyze OUTDIR [TSC_HZ]
Records are packed C structs (see wakecheck.c): wrec 72 bytes, srec 56 bytes, two phases per dump:
phase 1 = shared-umtx wake, phase 2 = AF_UNIX socket wake.  Wake from sender at t_pub; all times are TSC ticks."""
import json, socket, struct, sys, time
from pathlib import Path

WREC = struct.Struct('<5Qi6I4x')   # t_arm t_entry t_obs t_rep_pub t_rep_ret wait_rc seq0 seq1 cpu rep_sleepers timeouts sender_iter
SREC = struct.Struct('<3Qi5Ii4x')  # t_pub t_wake_ret t_reply_obs wake_rc sleepers wake_n cpu reply_ok reply_timeouts reply_wait_rc
assert WREC.size == 72 and SREC.size == 56
ETIMEDOUT = 60  # FreeBSD errno
LOST_MARGIN_US = 20.0


def pull(host, port, out, tries=60):
    last = None
    for _ in range(tries):
        try:
            s = socket.create_connection((host, port), timeout=10)
            break
        except OSError as e:
            last = e
            time.sleep(1)
    else:
        raise SystemExit(f'cannot connect {host}:{port}: {last}')
    data = bytearray()
    s.settimeout(150)
    while True:
        b = s.recv(65536)
        if not b:
            break
        data += b
    Path(out).write_bytes(data)
    return len(data)


def split(raw):
    phases, off = {}, 0
    while off < len(raw):
        nl = raw.index(b'\n', off)
        _, p, n = raw[off:nl].decode().split()
        off = nl + 1
        phases[int(p)] = raw[off:off + int(n)]
        off += int(n)
    return phases


def pct(v, q):
    if not v:
        return float('nan')
    v = sorted(v)
    return v[min(len(v) - 1, int(q * len(v)))]


def dist(name, v):
    if not v:
        return f'  {name}: n=0'
    return (f'  {name}: n={len(v)} p50={pct(v,.5):.1f} p90={pct(v,.9):.1f} p99={pct(v,.99):.1f} '
            f'p99.9={pct(v,.999):.1f} max={max(v):.1f} min={min(v):.1f} us')


def analyze(out, hz):
    out = Path(out)
    w_all = split((out / 'waiter.bin').read_bytes())
    s_all = split((out / 'sender.bin').read_bytes())
    us = 1e6 / hz
    result = {}
    for phase, label in ((1, 'umtx shared-key wake'), (2, 'AF_UNIX socket wake')):
        wraw, sraw = w_all.get(phase, b''), s_all.get(phase, b'')
        W = [WREC.unpack_from(wraw, i) for i in range(0, len(wraw) - WREC.size + 1, WREC.size)]
        S = [SREC.unpack_from(sraw, i) for i in range(0, len(sraw) - SREC.size + 1, SREC.size)]
        sent = len(S)
        wake_issued = sum(1 for s in S if s[3] != 1000 and (phase == 2 or s[4]))
        replied = sum(1 for s in S if s[7])
        woken = len(W)
        lost = benign_late = unarmed = 0
        wake_lat, reply_lat, rtt, cpus_w, cpus_s = [], [], [], {}, {}
        offs = []
        pairs = [(w, S[w[11]]) for w in W if w[11] < len(S)]
        for w, s in pairs:
            t_arm, t_entry, t_obs, t_rep_pub, t_rep_ret, wrc, seq0, seq1, cpu, repsl, tmo, siter = w
            t_pub, t_wake_ret, t_reply_obs = s[0], s[1], s[2]
            if phase == 1:
                if wrc == -ETIMEDOUT and seq1 != seq0:
                    if s[4] != 0 and (t_pub - t_arm) * us > LOST_MARGIN_US:
                        lost += 1
                    else:
                        benign_late += 1
                if s[4] == 0:
                    unarmed += 1
            if s[7]:
                rtt.append((t_reply_obs - t_pub) * us)
                offs.append(((t_obs - t_pub) - (t_reply_obs - t_rep_pub)) / 2.0)
            cpus_w[cpu] = cpus_w.get(cpu, 0) + 1
            cpus_s[s[6]] = cpus_s.get(s[6], 0) + 1
        off = sorted(offs)[len(offs) // 2] if offs else 0.0
        for w, s in pairs:
            if not s[7]:
                continue
            wake_lat.append(((w[2] - s[0]) - off) * us)
            reply_lat.append(((s[2] - w[3]) + off) * us)
        raw_wake = [(w[2] - s[0]) * us for w, s in pairs]
        print(f'== phase {phase}: {label}')
        print(f'  sent={sent} wake_issued={wake_issued} woken(waiter observed)={woken} replied={replied} '
              f'lost_wake(blocked, slept through a successful WAKE)={lost} timeout_with_seq_advanced_benign={benign_late} '
              f'wake_skipped_waiter_unarmed={unarmed}')
        print(dist('RTT t_pub->reply_obs (sender clock only, headline)', rtt))
        print(f'  one-way TSC offset estimate (waiter-sender) = {off*us:.2f} us  (RTT-symmetry; UNKNOWN true offset)')
        print(dist('wake latency t_pub->waiter obs (offset-corrected)', wake_lat))
        print(dist('reply latency waiter reply_pub->sender obs (offset-corrected)', reply_lat))
        print(dist('wake latency RAW (no offset correction)', raw_wake))
        print(f'  waiter cpu histogram={cpus_w} sender cpu histogram={cpus_s} (0xffffffff = getter unavailable)')
        result[phase] = dict(sent=sent, woken=woken, replied=replied, lost=lost)
    return result


if __name__ == '__main__':
    if sys.argv[1] == 'pull':
        host, out = sys.argv[2], Path(sys.argv[3])
        out.mkdir(parents=True, exist_ok=True)
        for name, port in (('waiter', 9543), ('sender', 9544)):
            print(name, pull(host, port, out / f'{name}.bin'), 'bytes')
    else:
        r = analyze(sys.argv[2], float(sys.argv[3]) if len(sys.argv) > 3 else 1.5963e9)
        print(json.dumps(r))
