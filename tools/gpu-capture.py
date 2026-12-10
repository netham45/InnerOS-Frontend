#!/usr/bin/env python3
"""Save native gpud capture streams on the PC (never on the PS5)."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import socket

PORTS = {'wire': 7727, 'cpu': 7728, 'gpu': 7729}


def collect(host: str, kind: str, path: Path) -> None:
    # The PC must connect before the capture starts. EOF marks the end of a
    # transport, not proof of a complete capture (wire END / valid JSON do).
    with socket.create_connection((host, PORTS[kind]), timeout=10) as peer:
        peer.settimeout(None)
        with path.open('xb') as output:
            while block := peer.recv(1024 * 1024):
                output.write(block)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('host', help='PS5 IP/hostname')
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--wire', type=Path, metavar='TRACE.p5g')
    mode.add_argument('--timeline', type=Path, metavar='PREFIX')
    args = parser.parse_args()
    if args.wire:
        collect(args.host, 'wire', args.wire)
    else:
        with ThreadPoolExecutor(max_workers=2) as workers:
            cpu = workers.submit(collect, args.host, 'cpu', Path(str(args.timeline) + '.cpu'))
            gpu = workers.submit(collect, args.host, 'gpu', Path(str(args.timeline) + '.gpu.json'))
            cpu.result()
            gpu.result()


if __name__ == '__main__':
    main()
