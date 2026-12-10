#!/usr/bin/env python3
"""Save native gpud capture streams on the PC (never on the PS5)."""
import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path
import socket
from threading import Event

PORTS = {'wire': 7727, 'cpu': 7728, 'gpu': 7729}


def collect(host: str, kind: str, path: Path, cancel: Event) -> None:
    # EOF is transport completion, not proof of a complete trace. Check
    # wire END / P5TL1 row count / Mesa JSON after capture.
    if cancel.is_set():
        return
    with socket.create_connection((host, PORTS[kind]), timeout=10) as peer:
        peer.settimeout(1)
        with path.open('xb') as output:
            while not cancel.is_set():
                try:
                    block = peer.recv(1024 * 1024)
                except socket.timeout:
                    continue
                if not block:
                    return
                output.write(block)
    raise RuntimeError(f'{kind} capture cancelled after another stream failed')

def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('host', help='PS5 IP/hostname')
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--wire', type=Path, metavar='TRACE.p5g')
    mode.add_argument('--timeline', type=Path, metavar='PREFIX')
    args = parser.parse_args()
    cancel = Event()
    if args.wire:
        collect(args.host, 'wire', args.wire, cancel)
    else:
        with ThreadPoolExecutor(max_workers=2) as workers:
            futures = [
                workers.submit(collect, args.host, 'cpu', Path(str(args.timeline) + '.cpu'), cancel),
                workers.submit(collect, args.host, 'gpu', Path(str(args.timeline) + '.gpu.json'), cancel),
            ]
            try:
                for future in as_completed(futures):
                    future.result()
            except BaseException:
                cancel.set()
                raise


if __name__ == '__main__':
    main()
