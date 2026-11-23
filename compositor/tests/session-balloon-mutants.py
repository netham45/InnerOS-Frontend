#!/usr/bin/env python3
"""Mutation check for the balloon wiring in compositor/src/session_ps5.c: each mutant must make `PS5WL_SESSION_CASE=balloon session_ps5.sh` FAIL.
usage: PS5WL_ABI_DIR=<core include dir with LKL_CTL_BALLOON> session-balloon-mutants.py"""
import os, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / 'compositor/src/session_ps5.c'
MUTANTS = [
 ('the balloon is never configured', '#if defined(PS5WL_BALLOON) && PS5WL_BALLOON\n\tballoon_configure();\n#endif', ''),
 ('the arena never starts', '#if defined(PS5WL_BALLOON) && PS5WL_BALLOON\n\tballoon_start();\n#endif', ''),
 ('the arena is not stopped at HALT', '#if defined(PS5WL_BALLOON) && PS5WL_BALLOON\n\t\t\tballoon_halted();\n#endif', ''),
 ('the donation is released under live lent ranges', 'if (balloon_retained_bytes) {', 'if (0) {'),
 ('the live bytes are not remembered at HALT', 'balloon_retained_bytes = st.used_bytes;', 'balloon_retained_bytes = 0;'),
 ('the capacity ignores the BOOT reserve', 'donation.total - ((uint64_t)PS5WL_BOOT_RESERVE_MIB << 20));', 'donation.total);'),
 ('the Venus pool gets no arena hooks', '\t.dmem_alloc = venus_chunk_dmem_alloc,\n\t.dmem_free = venus_chunk_dmem_free,\n', ''),
 ('the floor is not passed', '.floor_bytes = (uint64_t)PS5WL_BALLOON_FLOOR_MIB << 20, .contig = 1,', '.floor_bytes = 0, .contig = 1,'),
 ('contiguous windows are not asked for', '.contig = 1, .log = balloon_log', '.contig = 0, .log = balloon_log'),
]
orig = SRC.read_text()
bad = 0
d = ROOT / 'build/host/session-balloon-mutants'
d.mkdir(parents=True, exist_ok=True)
def run(path):
    env = dict(os.environ, PS5WL_SESSION_CASE='balloon', PS5WL_SESSION_SRC=str(path))
    r = subprocess.run(['sh', str(ROOT / 'compositor/tests/session_ps5.sh')], env=env, capture_output=True, text=True)
    return r.returncode, r.stdout + r.stderr
rc, out = run(SRC)
print('baseline:', 'PASS' if rc == 0 else 'FAIL')
if rc:
    print(out[-800:]); sys.exit(2)
for i, (name, old, new) in enumerate(MUTANTS):
    if orig.count(old) != 1:
        print('pattern not unique/found:', name); sys.exit(2)
    p = d / 'session_ps5.c'
    p.write_text(orig.replace(old, new))
    rc, out = run(p)
    err = [l for l in out.splitlines() if l.startswith('FAIL') or 'error:' in l][:1]
    print('%-9s %s  %s' % ('DEAD' if rc else 'SURVIVED', name, err[0][:90] if err else ''))
    bad += rc == 0
print('%d mutants, %d survived' % (len(MUTANTS), bad))
sys.exit(1 if bad else 0)
