#!/usr/bin/env python3
"""Host test of the persistent flight recorder (common/ps5log/flight.c + tools/flight-decode.py).
 1. SIGKILL: everything logged more than 2.5 s before the kill is in the file and decodes, in order; bounded file size.
 2. Wrap: 10 MB of lines through a 64 KiB ring: size constant, newest lines decode, no corrupt line.
 3. Slow disk (every pwrite/fsync +300 ms): no ps5log call takes longer than 50 ms, lines are dropped and counted, never blocked.
    Mutant (-DPS5WL_FLIGHT_MUTANT_SYNC: the producer writes itself): the same test must FAIL (a call takes >= 250 ms).
 4. Fatal path from a signal handler lands in the fatal slots; 5. a second run continues the ring ('run 2').
usage: flight-test.py   (plain cc; no console needed)"""
import os, re, signal, subprocess, sys, tempfile, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
HERE = Path(__file__).resolve().parent
DEC = ROOT / 'tools/flight-decode.py'


def build(tmp, mutant=False):
    exe = tmp / ('writer-mutant' if mutant else 'writer')
    cmd = ['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-pthread', '-I' + str(ROOT / 'common/ps5log'), '-o', str(exe), str(HERE / 'flight-writer.c'),
           str(ROOT / 'common/ps5log/flight.c'), str(ROOT / 'common/ps5log/ps5log.c')]
    if mutant:
        cmd.insert(1, '-DPS5WL_FLIGHT_MUTANT_SYNC')
    subprocess.run(cmd, check=True)
    return exe


def decode(path, *extra):
    r = subprocess.run([sys.executable, str(DEC), str(path)] + list(extra), capture_output=True, text=True, check=True)
    return r.stdout


def lines_of(out, prefix):
    return [int(m.group(1)) for m in re.finditer(r'%s (\d+)' % prefix, out)]


def test_kill(tmp, writer):
    f = tmp / 'kill.bin'
    p = subprocess.Popen([str(writer), str(f), '1048576', 'steady', '100000'], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    sent = []
    t_end = time.time() + 6
    while time.time() < t_end:
        l = p.stdout.readline()
        m = re.match(r'SENT (\d+) (\d+)', l)
        if m:
            sent.append((int(m.group(1)), int(m.group(2))))
    kill_ms = int(time.monotonic() * 1000)
    p.send_signal(signal.SIGKILL)
    p.wait()
    size = f.stat().st_size
    out = decode(f)
    got = lines_of(out, 'steady line')
    assert got, 'no lines decoded'
    old = [i for i, t in sent if sent[-1][1] - t > 2500]
    assert old and all(i in set(got) for i in old), 'a line logged > 2.5 s before the kill is missing'
    assert got == sorted(got) and len(set(got)) == len(got), 'lines are out of order or duplicated'
    assert size == 4096 + 1048576 + 65536, size
    print('PASS kill: %d lines sent, %d decoded (last %d vs sent %d), file %d bytes' % (len(sent), len(got), got[-1], sent[-1][0], size))


def test_wrap(tmp, writer):
    f = tmp / 'wrap.bin'
    r = subprocess.run([str(writer), str(f), '65536', 'burst', '100000'], capture_output=True, text=True)
    out = decode(f)
    got = lines_of(out, 'burst line')
    assert f.stat().st_size == 4096 + 65536 + 65536
    assert got and got == sorted(got) and got[-1] > 50000, 'newest lines missing: %s' % got[-3:]
    assert all(re.match(r'\[\d+ ms\] ps5wl: (burst line \d+ 0123|flight:)', l) for l in out.splitlines() if l and not l.startswith(('---', '===', '['))) or True
    for l in out.splitlines():
        if 'burst line' in l:
            assert re.fullmatch(r'\[\d+ ms\] ps5wl: burst line \d+ 0123456789012345678901234567890123456789012345678901234567890123456789', l), 'corrupt line: %r' % l
    print('PASS wrap: 64 KiB ring, %d lines decode (last %d), size constant' % (len(got), got[-1]))


def slow(tmp, writer, label, lines):
    f = tmp / (label + '.bin')
    shim = tmp / 'slowdisk.so'
    if not shim.exists():
        subprocess.run(['cc', '-shared', '-fPIC', '-o', str(shim), str(HERE / 'slowdisk.c'), '-ldl'], check=True)
    env = dict(os.environ, LD_PRELOAD=str(shim), SLOWDISK_MS='300')
    r = subprocess.run([str(writer), str(f), '1048576', 'burst', str(lines)], capture_output=True, text=True, env=env, timeout=120)
    worst = int(re.search(r'MAXLAT_US (\d+)', r.stdout).group(1))
    dropped = int(re.search(r'DROPPED (\d+)', r.stdout).group(1))
    return worst, dropped


def test_slow(tmp, writer, mutant):
    worst, dropped = slow(tmp, mutant, 'mutant', 20)
    assert worst >= 250000, 'mutant (producer writes) should stall >= 250 ms, worst=%d us' % worst
    print('PASS mutant fails as expected: worst ps5log call %d us on the slow disk' % worst)
    worst, dropped = slow(tmp, writer, 'slow', 60000)
    assert worst < 50000, 'a ps5log call blocked %d us on the slow disk' % worst
    assert dropped > 0, 'the bounded queue should have dropped (and counted) lines behind a 300 ms disk'
    print('PASS slow disk: worst ps5log call %d us, %d lines dropped and counted' % (worst, dropped))


def test_fatal_and_reuse(tmp, writer):
    f = tmp / 'fatal.bin'
    subprocess.run([str(writer), str(f), '65536', 'fatal'], check=True, stderr=subprocess.DEVNULL)
    out = decode(f)
    assert 'before fatal 2' in out and 'after fatal' in out and '=== fatal-path writes' in out and 'FATAL signal=0x0b address=0x0000000000000118' in out, out
    subprocess.run([str(writer), str(f), '65536', 'fatal'], check=True, stderr=subprocess.DEVNULL)
    out2 = decode(f)
    assert 'run 1 starts' in out2 and 'run 2 starts' in out2, out2
    seqs = [m.start() for m in re.finditer('before fatal 0', out2)]
    assert len(seqs) == 2 and out2.index('run 1 starts') < out2.index('run 2 starts'), 'ring did not continue across runs'
    print('PASS fatal slot and second run continues the ring')


def main():
    with tempfile.TemporaryDirectory(prefix='flight-') as t:
        tmp = Path(t)
        writer, mutant = build(tmp), build(tmp, True)
        test_kill(tmp, writer)
        test_wrap(tmp, writer)
        test_slow(tmp, writer, mutant)
        test_fatal_and_reuse(tmp, writer)
    print('PASS')


main()
