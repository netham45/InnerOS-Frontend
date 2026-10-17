#!/usr/bin/env python3
"""Coordinator-authorized T1 -> T2 -> T3 listening loop; hard cap20min.
Create build/ps5/evidence/audio/stop-loop to stop between bounded tests.
Never run this without the console baton and an agreed human listening window.
"""
from pathlib import Path
import datetime
import fcntl
import re
import subprocess
import time

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / 'build/ps5/evidence/audio'
BIN = ROOT / 'build/ps5/audio-probes'
CTL = ROOT / 'tools/ps5ctl'
COMPOSITOR = ROOT / 'build/ps5/evidence/gpu/stop-trace-compositor-60.elf'
OUT.mkdir(parents=True, exist_ok=True)
STOP = OUT / 'stop-loop'
DEADLINE = None


def bounded_timeout(limit):
    remaining = limit if DEADLINE is None else min(limit, DEADLINE - time.monotonic())
    if remaining <= 0:
        raise RuntimeError('20min hard deadline reached; STOP console actions')
    return remaining


def note(text):
    line = datetime.datetime.now().astimezone().isoformat() + ' ' + text
    with (OUT / 'loop.log').open('a') as stream:
        stream.write(line + '\n')
    print(line, flush=True)


def ctl(*args, **kw):
    return subprocess.run([str(CTL), *map(str, args)], cwd=ROOT, timeout=bounded_timeout(35), **kw)


def snapshot(path):
    result = ctl('ps', capture_output=True, text=True)
    path.write_text(result.stdout + result.stderr)
    if result.returncode:
        raise RuntimeError('ps failed: STOP ALL CONSOLE ACTIONS; last logs saved')
    return result.stdout


def diagnostic(elf, log):
    stream = log.open('w')
    proc = subprocess.Popen([str(ROOT / 'launcher/test.sh'), '--diagnostic-elf', str(elf)],
                            cwd=ROOT, stdout=stream, stderr=subprocess.STDOUT)
    return proc, stream


def wait_diag(proc, stream, path):
    rc = proc.wait(timeout=bounded_timeout(100))
    stream.close()
    if rc or 'diagnostic result=0 child=' not in path.read_text():
        raise RuntimeError(f'app failed to exit cleanly; STOP: {path}')


def background(test, base):
    note(f'START T{test} background20s')
    port = 9639 + test
    with base.with_suffix('.log').open('w') as stream:
        pull = subprocess.Popen([str(CTL), 'logs', '--port', str(port), '--retry', '15'],
                                cwd=ROOT, stdout=stream, stderr=subprocess.STDOUT)
        try:
            launched = ctl('run', BIN / f'ps5wl-audio-t{test}.elf', capture_output=True, text=True)
            base.with_suffix('.deploy.log').write_text(launched.stdout + launched.stderr)
            if launched.returncode:
                raise RuntimeError('background tone launch failed')
            pull.wait(timeout=bounded_timeout(30))
        finally:
            if pull.poll() is None:
                pull.terminate()
                pull.wait(timeout=5)
    text = base.with_suffix('.log').read_text()
    if pull.returncode or 'EXIT 0' not in text:
        raise RuntimeError(f'tone failed/missing EXIT: {base}')
    state = snapshot(base.with_suffix('.after.log'))
    match = re.search(r'T\d pid=(\d+)', text)
    if not match:
        raise RuntimeError('tone PID absent from log')
    pid = int(match.group(1))
    if any(row.startswith(str(pid) + '\t') for row in state.splitlines()):
        # Positively identified receipt-owned tone; never kill the app/keepalive.
        result = ctl('kill', pid, '--force', capture_output=True, text=True)
        base.with_suffix('.kill.log').write_text(result.stdout + result.stderr)
        if result.returncode:
            raise RuntimeError('owned background tone failed to stop')
    note(f'END T{test} EXIT0')


def main():
    global DEADLINE
    lock = (OUT / '.runner.lock').open('w')
    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    if STOP.exists():
        raise SystemExit('stop-loop exists; coordinator must remove it before a new window')
    DEADLINE = deadline = time.monotonic() + 1200
    cycle = 0
    session = datetime.datetime.now().strftime('%Y%m%dT%H%M%S')
    while not STOP.exists() and deadline - time.monotonic() > 130:
        cycle += 1
        prefix = f'listen-{session}-{cycle:02}'
        base = OUT / prefix
        state = snapshot(base.with_suffix('.before.log'))
        if any(name in state for name in ['eboot.bin', 'ps5wl-diagnostic-', 'ps5wl-launch-diag']):
            raise RuntimeError('foreground app already running; do not close it')
        t1log = OUT / f'{prefix}-t1.log'
        note('START T1 foreground20s 440Hz2beeps')
        proc, stream = diagnostic(BIN / 'ps5wl-audio-t1.elf', t1log)
        wait_diag(proc, stream, t1log)
        if 'EXIT 0' not in t1log.read_text():
            raise RuntimeError('T1 missing successful EXIT')
        snapshot(OUT / f'{prefix}-t1.after.log')
        note('END T1 EXIT0 LoadExec child disappeared')
        if STOP.exists():
            break
        comp_log = OUT / f'{prefix}-compositor.log'
        note('START bounded compositor for T2,T3')
        proc, stream = diagnostic(COMPOSITOR, comp_log)
        ready_deadline = min(time.monotonic() + 30, deadline)
        while 'Running Wayland compositor' not in comp_log.read_text():
            if proc.poll() is not None or time.monotonic() >= ready_deadline:
                raise RuntimeError('compositor not ready; STOP and inspect app ownership')
            time.sleep(0.1)
        state = snapshot(OUT / f'{prefix}-compositor.ready.log')
        # This preserved bounded compositor autostarts its receipt-owned demo.
        for row in state.splitlines():
            fields = row.split('\t')
            if len(fields) > 1 and fields[1] == 'ps5wl-demo.elf':
                result = ctl('kill', fields[0], capture_output=True, text=True)
                (OUT / f'{prefix}-demo.kill.log').write_text(result.stdout + result.stderr)
                if result.returncode:
                    raise RuntimeError('owned demo kill failed; STOP before compositor deadline')
        for test in [2, 3]:
            if STOP.exists():
                break
            background(test, OUT / f'{prefix}-t{test}')
        wait_diag(proc, stream, comp_log)
        snapshot(OUT / f'{prefix}-compositor.after.log')
        note('END bounded compositor LoadExec child disappeared')
    note('STOP listening loop requested or20min cap; no owned app left running')


if __name__ == '__main__':
    try:
        main()
    except Exception as error:
        note('ERROR ' + str(error))
        raise
