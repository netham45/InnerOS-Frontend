#!/usr/bin/env python3
"""Run one wakecheck case on the PS5 through ps5/console.py only (never ps5ctl upload/run/launch).

usage: run.py {state|sys|big|bigsend} EVIDENCE_DIR  (state = read-only stat check of /data/ps5wl and /system_ex/app/PSWL00002)
  sys : S->S control. waiter-sys payload, then sender payload.
  bigsend : BigApp->S (case B): driverb injects the BigApp sender (creates the shm, listens), then the system waiter payload connects.
  big : S->BigApp. driver payload (launcher diagnostic driver; hbldr_launch injects the BigApp waiter), then sender payload.
Refuses unless `console.py ps` shows the idle baseline (80/81 processes, no payload). Prints the final ps.
Both sides bound themselves (watchdog 110 s); this script never kills anything. If the BigApp is still present at the end it
reports that and stops: the shipping close (ps5wl-close.elf as lklfb-wakecheck-close.elf) is then a manual, reviewed step."""
import json, subprocess, sys, time
from pathlib import Path

CONSOLE = Path('/home/netham45/lkl-ps5-launch/ps5/console.py')
BUILD = Path('/home/netham45/ps5_wayland/build/ps5/wakecheck')
REPORT = Path(__file__).with_name('report.py')
IDLE = (80, 81)


def con(*args, check=True, **kw):
    r = subprocess.run(['python3', str(CONSOLE), *args], capture_output=True, text=True, cwd=CONSOLE.parent, **kw)
    if check and r.returncode:
        raise SystemExit(f'console.py {args} failed rc={r.returncode}: {r.stderr or r.stdout}')
    return r


def ps():
    return json.loads(con('ps').stdout)['processes']


def baseline(label):
    p = ps()
    names = sorted(x['name'] for x in p)
    print(f'[{label}] ps count={len(p)} lklfb/payload-like={[n for n in names if n.startswith("lklfb") or n == "payload.elf" or n.startswith("linux-") or "wakecheck" in n or n.startswith("ps5wl")]}')
    return p


def collector(port, path, deadline):
    return subprocess.Popen(['python3', str(CONSOLE), 'logs', '--port', str(port), '--retry', '120', '--deadline', str(deadline)],
                            stdout=open(path, 'w'), stderr=subprocess.STDOUT, cwd=CONSOLE.parent)


def wait_for(path, token, seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if token in Path(path).read_text(errors='replace'):
            return True
        time.sleep(1)
    return False


def main():
    case, ev = sys.argv[1], Path(sys.argv[2])
    ev.mkdir(parents=True, exist_ok=True)
    p = baseline('before')
    if len(p) not in IDLE or any(x['name'].startswith(('lklfb', 'linux-', 'ps5wl')) or x['name'] == 'payload.elf' for x in p):
        raise SystemExit('refusing: console is not at the idle baseline')
    if case == 'state':
        # Read-only stat() of /data/ps5wl and the fake BigApp title dir (launcher/state.c); decides whether 'big' would write /system_ex.
        con('upload', str(BUILD / 'lklfb-wakecheck-state.elf'), '--name', 'lklfb-wakecheck-state.elf')
        l = collector(9584, ev / 'state.log', 60)
        con('launch', 'lklfb-wakecheck-state.elf')
        l.wait(timeout=70)
        print((ev / 'state.log').read_text())
        time.sleep(12)
        p = baseline('after')
        print('FINAL ps count', len(p), 'BASELINE' if len(p) in IDLE else 'NOT BASELINE')
        return
    # (first ELF, its log port/file, driver log?, second ELF, its log port/file)
    plan = {
        'sys':     ('lklfb-wakecheck-waiter-sys.elf', 9541, 'waiter.log', False, 'lklfb-wakecheck-sender.elf', 9542, 'sender.log'),
        'big':     ('lklfb-wakecheck-driver.elf',     9541, 'waiter.log', True,  'lklfb-wakecheck-sender.elf', 9542, 'sender.log'),
        'bigsend': ('lklfb-wakecheck-driverb.elf',    9542, 'sender.log', True,  'lklfb-wakecheck-waiter-sysc.elf', 9541, 'waiter.log'),
    }
    first, p1, f1, driver, second, p2, f2 = plan[case]
    for name in (first, second):
        con('upload', str(BUILD / name), '--name', name)
    host = subprocess.run(['python3', '-c', 'import console;print(console.Client().host)'], capture_output=True, text=True,
                          cwd=CONSOLE.parent).stdout.strip()
    logs = []
    if driver:
        logs.append(collector(9586, ev / 'driver.log', 200))
    logs.append(collector(p1, ev / f1, 200))
    con('launch', first)
    if not wait_for(ev / f1, 'READY', 120):
        print('first side never reported READY; leaving everything to its own watchdog')
        sys.exit(2)
    logs.append(collector(p2, ev / f2, 200))
    con('launch', second)
    r = subprocess.run(['python3', str(REPORT), 'pull', host, str(ev)], capture_output=True, text=True)
    print(r.stdout, r.stderr)
    for l in logs:
        try:
            l.wait(timeout=200)
        except subprocess.TimeoutExpired:
            print('log collector timed out:', l.args)
    if (ev / 'waiter.bin').exists() and (ev / 'sender.bin').exists():
        print(subprocess.run(['python3', str(REPORT), 'analyze', str(ev)], capture_output=True, text=True).stdout)
    time.sleep(10)
    p = baseline('after')
    print('FINAL ps count', len(p), 'BASELINE' if len(p) in IDLE else 'NOT BASELINE')


main()
