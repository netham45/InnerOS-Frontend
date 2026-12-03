#!/usr/bin/env python3
"""Record and enforce the PS5 installer linker environment before linking."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]
PACKAGES = Path('/etc/ps5wl-packages.txt')


def version(*argv):
    try:
        return subprocess.check_output(argv, text=True, stderr=subprocess.STDOUT).strip().splitlines()[0]
    except (OSError, subprocess.CalledProcessError) as error:
        raise SystemExit(f'PS5 installer toolchain unavailable: {argv}: {error}') from error


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    lock_file = ROOT / 'env/env.lock.json'
    containerfile = ROOT / 'env/Containerfile'
    lock = json.loads(lock_file.read_text())
    lock_sha256 = hashlib.sha256(lock_file.read_bytes() + containerfile.read_bytes()).hexdigest()
    llvm_major = lock['llvm_version']
    sdk = Path(os.environ.get('PS5_PAYLOAD_SDK', ROOT / '.sdk'))
    sdk_marker = sdk / '.ps5wl-sdk-sha256'
    actual = {
        'clang': version('clang', '--version'),
        'lld': version('ld.lld', '--version'),
        'sdk_llvm_config': version(str(sdk / 'bin/prospero-llvm-config'), '--version'),
        'sdk_marker': sdk_marker.read_text().strip() if sdk_marker.is_file() else None,
        'container_image': lock['image'],
        'container_image_digest': os.environ.get('PS5WL_ENV_IMAGE_DIGEST'),
        'container_lock_sha256': os.environ.get('PS5WL_ENV_LOCK_SHA256'),
        'container_marker': Path('/run/.containerenv').is_file(),
        'packages_sha256': hashlib.sha256(PACKAGES.read_bytes()).hexdigest() if PACKAGES.is_file() else None,
    }
    pinned = (bool(re.search(rf'\bclang version {llvm_major}\.', actual['clang']))
              and actual['lld'].startswith(f'LLD {llvm_major}.')
              and actual['sdk_llvm_config'].startswith(f'{llvm_major}.')
              and actual['packages_sha256'] is not None
              and actual['container_marker']
              and actual['container_lock_sha256'] == lock_sha256
              and bool(re.fullmatch(r'sha256:[0-9a-f]{64}', actual['container_image_digest'] or '')))
    override = os.environ.get('PS5WL_ALLOW_UNPINNED_TOOLCHAIN') == '1'
    if not pinned and not override:
        raise SystemExit('PS5 installer toolchain REFUSED: expected LLVM '
                         f'{llvm_major} via env/run, container digest and lock receipt; '
                         f'actual={json.dumps(actual, sort_keys=True)}. '
                         'Use launcher Makefile without PS5WL_BUILD_ENV=1; '
                         'PS5WL_ALLOW_UNPINNED_TOOLCHAIN=1 is an explicit, recorded exception.')
    receipt = {
        'format': 1,
        'llvm_expected': llvm_major,
        'base_image': lock['base_image'],
        'container_lock_expected_sha256': lock_sha256,
        'image': actual,
        'pinned': pinned,
        'explicit_unpinned_override': override and not pinned,
        'link_build_id': 'md5',
        'file_prefix_map': '<source-root>=.',
    }
    temporary = args.output.with_name(args.output.name + '.pending')
    temporary.write_text(json.dumps(receipt, sort_keys=True, indent=2) + '\n')
    temporary.replace(args.output)
    print('PS5 installer toolchain ' + ('PINNED' if pinned else 'EXPLICIT OVERRIDE')
          + f' clang={actual["clang"]} lld={actual["lld"]}'
          + f' image={actual["container_image_digest"]}')


if __name__ == '__main__':
    main()
