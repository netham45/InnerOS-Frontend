#!/usr/bin/env python3
"""Plain-payload B1/B3 or logged-user B4/B5/B6 listening probes.
Console execution requires --ack-listening and coordinator authorization.
Use --test N --once for a single launch; API rejection stops even loop mode.
Create evidence/audio/stop-background-loop (or signal this HOST runner) for
a graceful active-tone stop. Watchdogs are emergency exits, not safe teardown.
"""
import argparse
import datetime
import fcntl
import json
import os
from pathlib import Path
import re
import signal
import socket
import subprocess
import time

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / 'build/ps5/evidence/audio'
BIN = ROOT / 'build/ps5/audio-probes'
CTL = ROOT / 'tools/ps5ctl'
STOP = OUT / 'stop-background-loop'
B2_REASON = 'no verified argument/return ABI for GetFocusEnablePid/AttachToApplicationByPid; reviewed sources are placeholders or stubs'
stopping = False
hard_deadline = None


def stop_signal(signum, frame):
    global stopping
    stopping = True


def requested():
    return stopping or STOP.exists()


def note(text):
    line = datetime.datetime.now().astimezone().isoformat() + ' ' + text
    with (OUT / 'background-loop.log').open('a') as stream:
        stream.write(line + '\n')
    print(line, flush=True)


def ctl(*args, **kwargs):
    timeout = 30 if hard_deadline is None else min(30, hard_deadline - time.monotonic())
    if timeout <= 0:
        raise RuntimeError('20min hard deadline reached; STOP console actions')
    return subprocess.run([str(CTL), *map(str, args)], cwd=ROOT, timeout=timeout, **kwargs)


def snapshot(path):
    result = ctl('ps', capture_output=True, text=True)
    path.write_text(result.stdout + result.stderr)
    if result.returncode:
        raise RuntimeError('ps failed: STOP ALL CONSOLE ACTIONS; no further health checks or cleanup calls')


def request_tone_stop(port):
    # The payload polls its dedicated control listener every16 grains (~85ms).
    with socket.create_connection((os.environ.get('PS5_HOST', '192.168.3.211'), port), timeout=2):
        pass


def run_tone(test, base, deadline):
    snapshot(base.with_suffix('.before.log'))
    note(f'START B{test} plain payload20s')
    port = 9642 + test
    stop_sent = False
    with base.with_suffix('.log').open('w') as stream:
        pull = subprocess.Popen([str(CTL), 'logs', '--port', str(port), '--retry', '15'],
                                cwd=ROOT, stdout=stream, stderr=subprocess.STDOUT)
        try:
            deployed = ctl('run', BIN / f'ps5wl-audio-b{test}.elf', capture_output=True, text=True)
            base.with_suffix('.deploy.log').write_text(deployed.stdout + deployed.stderr)
            if deployed.returncode:
                raise RuntimeError('deployment failed; stop and inspect owned payload')
            log_deadline = min(deadline, time.monotonic() + 42)
            while True:
                try:
                    pull.wait(timeout=0.2)
                    break
                except subprocess.TimeoutExpired:
                    if requested() and not stop_sent:
                        try:
                            request_tone_stop(port + 1)
                            stop_sent = True
                            note(f'STOP requested B{test} via control TCP{port + 1}')
                        except OSError:
                            # A stop can race startup/normal teardown. The payload's
                            # own35s alarm remains authoritative; wait for its EXIT.
                            pass
                    if time.monotonic() >= log_deadline:
                        raise RuntimeError('tone log deadline; no further console actions before coordinator review')
        finally:
            if pull.poll() is None:
                pull.terminate()
                pull.wait(timeout=5)
    text = base.with_suffix('.log').read_text()
    exits = re.findall(r'\bEXIT (\d+)\b', text)
    record = dict(test=f'B{test}', deploy_rc=deployed.returncode, log_rc=pull.returncode,
                  payload_exit=int(exits[-1]) if exits else None,
                  stop_control_sent=stop_sent, log=base.with_suffix('.log').name)
    base.with_suffix('.json').write_text(json.dumps(record, indent=2) + '\n')
    snapshot(base.with_suffix('.after.log'))
    if pull.returncode or not exits or int(exits[-1]) == 124:
        raise RuntimeError(f'incomplete/watchdog tone run: {base}; STOP for coordinator review')
    note(f'END B{test} EXIT{record["payload_exit"]}')
    return record["payload_exit"]


def main():
    global hard_deadline
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--ack-listening', action='store_true', required=True,
                        help='coordinator authorized this human-listening console window')
    parser.add_argument('--test', type=int, choices=(1, 3, 4, 5, 6),
                        help='select one background port/user variant')
    parser.add_argument('--once', action='store_true',
                        help='run one selected variant once, never retry')
    args = parser.parse_args()
    if args.once and args.test is None:
        parser.error('--once requires --test')
    OUT.mkdir(parents=True, exist_ok=True)
    lock = (OUT / '.runner.lock').open('w')
    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    if STOP.exists():
        raise SystemExit('stop-background-loop exists; remove it only for a newly authorized window')
    signal.signal(signal.SIGINT, stop_signal)
    signal.signal(signal.SIGTERM, stop_signal)
    hard_deadline = deadline = time.monotonic() + 1200
    session = datetime.datetime.now().strftime('%Y%m%dT%H%M%S')
    cycle = 0
    while not requested() and deadline - time.monotonic() > 150:
        cycle += 1
        for test in [args.test] if args.test else [1, 2, 3]:
            if requested() or deadline - time.monotonic() <= 150:
                break
            if test == 2:
                note('SKIP B2 ' + B2_REASON)
                continue
            result = run_tone(test, OUT / f'background-{session}-{cycle:02}-b{test}', deadline)
            if args.once or result:
                note(f'STOP after B{test}: single launch or API rejection; no retry')
                return
    note('STOP background loop: requested or20min cap; no foreground app was launched or signaled')


if __name__ == '__main__':
    try:
        main()
    except Exception as error:
        if OUT.exists():
            note('ERROR ' + str(error))
        raise
