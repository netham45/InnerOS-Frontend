#!/usr/bin/env python3
"""Bounded audio probes. Coordinate the console baton before invoking.
P1-app uses only the isolated foreground diagnostic; never closes other apps.
"""
import argparse
import fcntl
import json
from pathlib import Path
import re
import subprocess
import time

ROOT = Path(__file__).resolve().parents[2]
CTL = ROOT / 'tools/ps5ctl'
OUT = ROOT / 'build/ps5/evidence/audio'
BIN = ROOT / 'build/ps5/audio-probes'


def ctl(*args, **kw):
    return subprocess.run([str(CTL), *map(str, args)], cwd=ROOT, timeout=45, **kw)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('probe', choices=['p1', 'p1-app', 'p2', 'p3', 'p4', 'p5', 'p6', 'p7', 'p8', 'p8-absolute'])
    args = parser.parse_args()
    OUT.mkdir(parents=True, exist_ok=True)
    lock = (OUT / '.runner.lock').open('w')
    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    base = OUT / (time.strftime('%Y%m%dT%H%M%S-') + args.probe)
    def snapshot(suffix):
        with base.with_suffix(suffix).open('w') as stream:
            rc = ctl('ps', stdout=stream, stderr=subprocess.STDOUT).returncode
        if rc:
            raise SystemExit('Console ps failed: STOP all console actions; inspect last saved logs')
    snapshot('.before.log')
    before = base.with_suffix('.before.log').read_text()
    if args.probe == 'p1-app' and any(x in before for x in ['eboot.bin', 'ps5wl-launch-diag']):
        raise SystemExit('Foreground app detected; do not close it')
    host_rc = None
    helper_exit = None
    helper_rc = None
    with base.with_suffix('.log').open('w') as logs:
        if args.probe == 'p1-app':
            deploy_rc = subprocess.run([str(ROOT / 'launcher/test.sh'), '--diagnostic-elf',
                str(BIN / 'ps5wl-audio-p1-app.elf')], cwd=ROOT, stdout=logs,
                stderr=subprocess.STDOUT, timeout=130).returncode
            pull_rc = deploy_rc
        else:
            port = 9620 + int(args.probe.split('-')[0][1:]) - 1
            pull = subprocess.Popen([str(CTL), 'logs', '--port', str(port), '--retry', '20'],
                                    cwd=ROOT, stdout=logs, stderr=subprocess.STDOUT)
            try:
                with base.with_suffix('.deploy.log').open('w') as stream:
                    deploy_rc = ctl('run', BIN / f'ps5wl-audio-{args.probe}.elf',
                                    stdout=stream, stderr=subprocess.STDOUT).returncode
                if deploy_rc:
                    raise RuntimeError('Probe deployment failed')
                if args.probe in ['p5', 'p6']:
                    time.sleep(1)
                    helper_logs = base.with_suffix('.helper.log').open('w')
                    helper = subprocess.Popen([str(CTL), 'logs', '--port', str(port + 10), '--retry', '15'],
                                              stdout=helper_logs, stderr=subprocess.STDOUT)
                    try:
                        ctl('run', BIN / f'ps5wl-audio-{args.probe}-helper.elf', check=True)
                        helper.wait(timeout=55)
                    finally:
                        if helper.poll() is None:
                            helper.terminate()
                            helper.wait(timeout=5)
                        helper_logs.close()
                    helper_rc = helper.returncode
                    helper_exits = re.findall(r'\bEXIT (\d+)\b', base.with_suffix('.helper.log').read_text())
                    helper_exit = int(helper_exits[-1]) if helper_exits else None
                if args.probe == 'p7':
                    time.sleep(2)
                    with base.with_suffix('.nc.log').open('w') as stream:
                        host_rc = subprocess.run(['nc', '-z', '-v', '-w', '5', '192.168.3.211', '4713'],
                                                 stdout=stream, stderr=subprocess.STDOUT, timeout=10).returncode
                pull.wait(timeout=65)
                pull_rc = pull.returncode
            finally:
                if pull.poll() is None:
                    pull.terminate()
                    pull.wait(timeout=5)
    snapshot('.after.log')
    text = base.with_suffix('.log').read_text()
    exits = re.findall(r'\bEXIT (\d+)\b', text)
    result = dict(probe=args.probe, log=str(base.with_suffix('.log').relative_to(ROOT)),
                  deploy_rc=deploy_rc, log_rc=pull_rc, payload_exit=int(exits[-1]) if exits else None,
                  nc_rc=host_rc, helper_log_rc=helper_rc, helper_exit=helper_exit)
    base.with_suffix('.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps(result), flush=True)
    if not exits:
        raise SystemExit('Missing final EXIT: stop and inspect')
    if args.probe in ['p5', 'p6'] and helper_exit is None:
        raise SystemExit('Helper missing final EXIT: incomplete evidence; stop and inspect')


if __name__ == '__main__':
    main()
