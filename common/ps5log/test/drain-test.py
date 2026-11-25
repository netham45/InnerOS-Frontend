#!/usr/bin/env python3
"""Host test of the descriptor-2 drain (common/ps5log/ps5log.c: ps5log_drain_stderr / ps5log_stderr_stats).

The writer's stderr is a pipe this test never reads (the console's descriptor 2 is something nobody reads either, and RADV's PS5 winsys
prints a line to stderr for every sync-file export, under its queue's sync lock). With the drain, 4 MiB of stderr lines and 2000 ps5log()
lines go through in well under 5 s, descriptor 2 is non-blocking, the drain counts lines and keeps the latest one, and nothing reaches the
old descriptor. Mutants (each must FAIL the same checks): -DDRAIN_MUTANT_NONE (no drain: the writer blocks on the full pipe), and a source
mutant that leaves descriptor 2 blocking.
usage: drain-test.py   (plain cc; prints DRAIN_TEST_RESULT PASS|FAIL)"""
import re, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
HERE = Path(__file__).resolve().parent


def build(tmp, name, defines=(), source=None):
    src = source or (ROOT / 'common/ps5log/ps5log.c')
    exe = tmp / name
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-pthread', *defines, '-I' + str(ROOT / 'common/ps5log'), '-o', str(exe),
                    str(HERE / 'drain-writer.c'), str(src)], check=True)
    return exe


def check(exe):
    """-> (ok, detail)"""
    p = subprocess.Popen([str(exe)], stdout=subprocess.PIPE, stderr=subprocess.PIPE)   # stderr: never read while it runs
    try:
        p.wait(timeout=10)                  # stdout carries one short line: the writer never blocks on it
    except subprocess.TimeoutExpired:
        p.kill()
        p.wait()
        return False, 'writer still blocked after 10 s'
    out = p.stdout.read().decode()
    leaked = p.stderr.read()
    m = re.search(r'DRAIN was=(\S+) nonblock=(\d) write_ms=([\d.]+) bytes=(\d+) lines=(\d+) last=(.*)', out)
    if not m:
        return False, f'no DRAIN line: {out!r}'
    nonblock, write_ms, nbytes, lines, last = int(m.group(2)), float(m.group(3)), int(m.group(4)), int(m.group(5)), m.group(6)
    problems = []
    if not nonblock:
        problems.append('descriptor 2 is blocking')
    if write_ms > 5000:
        problems.append(f'writes took {write_ms:.0f} ms')
    if lines < 1000 or nbytes < 100000:
        problems.append(f'drain counted only {lines} lines / {nbytes} bytes')
    if 'drain test line' not in last and 'syncfd export' not in last:
        problems.append(f'latest line not kept: {last!r}')
    if leaked:
        problems.append(f'{len(leaked)} bytes reached the old descriptor 2')
    return not problems, ('; '.join(problems) or f'was={m.group(1)} write_ms={write_ms:.0f} lines={lines}')


def main():
    with tempfile.TemporaryDirectory() as d:
        tmp = Path(d)
        ok, detail = check(build(tmp, 'writer'))
        print(f'drain: {"PASS" if ok else "FAIL"} ({detail})')
        killed = 0
        ok_none, detail_none = check(build(tmp, 'writer-none', ['-DDRAIN_MUTANT_NONE']))
        print(f'mutant no-drain: {"KILLED" if not ok_none else "SURVIVED"} ({detail_none})')
        killed += not ok_none
        text = (ROOT / 'common/ps5log/ps5log.c').read_text()
        old = '    (void)nonblocking(STDERR_FILENO);\n    return 0;'
        if old not in text:
            print('mutant blocking-fd2: SETUP BROKEN')
        else:
            (tmp / 'ps5log-mut.c').write_text(text.replace(old, '    return 0;', 1))
            ok_blk, detail_blk = check(build(tmp, 'writer-blk', source=tmp / 'ps5log-mut.c'))
            print(f'mutant blocking-fd2: {"KILLED" if not ok_blk else "SURVIVED"} ({detail_blk})')
            killed += not ok_blk
        good = ok and killed == 2
        print('DRAIN_TEST_RESULT', 'PASS' if good else 'FAIL', f'({killed}/2 mutants killed)')
        return 0 if good else 1


sys.exit(main())
