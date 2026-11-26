#!/usr/bin/env python3
"""Stage the exact two ABI headers sealed alongside the target PS5 core blob.

The live lkl-kernel worktree is deliberately not a source of build headers.
Usage: stage-core-abi.py ABI_SEAL_JSON TARGET_BLOB STAGED_ABI_DIR
       stage-core-abi.py --verify-staged STAGED_ABI_DIR EXPECTED_BLOB_SHA256
       stage-core-abi.py --verify-gpu-ops STAGED_ABI_DIR HOST_OPS_HEADER
"""
import hashlib
import json
from pathlib import Path
import re
import sys

HEADERS = ('lkl_core_abi.h', 'lkl_bridge_abi.h')


def digest(path):
    sha = hashlib.sha256()
    with path.open('rb') as source:
        for block in iter(lambda: source.read(1024 * 1024), b''):
            sha.update(block)
    return sha.hexdigest()

def valid_hashes(seal):
    hashes = seal['headers']
    if set(hashes) != set(HEADERS):
        raise ValueError('seal must name exactly both core and bridge ABI headers')
    for value in (seal['blob_sha256'], *hashes.values()):
        if not isinstance(value, str) or not re.fullmatch(r'[0-9a-f]{64}', value):
            raise ValueError('malformed SHA256 in blob ABI seal')
    return hashes


def verify_staged(output_name, expected_blob_sha):
    out = Path(output_name).resolve(strict=True)
    seal = json.loads((out / 'abi-seal.json').read_text())
    hashes = valid_hashes(seal)
    if seal['blob_sha256'] != expected_blob_sha:
        raise ValueError('staged ABI receipt belongs to another target blob')
    for name in HEADERS:
        if digest(out / name) != hashes[name]:
            raise ValueError(f'staged {name} SHA256 differs from target blob receipt')
    print(f'PS5 core ABI VERIFIED blob_sha256={expected_blob_sha} '
          f'core={hashes[HEADERS[0]]} bridge={hashes[HEADERS[1]]}')


def gpu_ops_block(text):
    """The struct lkl_gpu_host_ops section: from its banner to the layout assert."""
    start = text.index('/* ---- the GPU host')
    end_marker = '"gpu host ops layout");\n'
    return text[start:text.index(end_marker, start) + len(end_marker)]


def verify_gpu_ops(staged_name, header_name):
    core = gpu_ops_block((Path(staged_name) / 'lkl_core_abi.h').read_text())
    if core not in Path(header_name).read_text():
        raise ValueError(f'{header_name} does not carry the sealed core ABI struct lkl_gpu_host_ops byte for byte')
    print(f'PS5 gpu host ops ABI VERIFIED {header_name}')


def stage(receipt_name, target_name, output_name):
    receipt = Path(receipt_name).resolve(strict=True)
    target = Path(target_name).resolve(strict=True)
    out = Path(output_name).resolve()
    seal = json.loads(receipt.read_text())
    blob = Path(seal['blob']).resolve(strict=True)
    headers_dir = Path(seal['headers_dir']).resolve(strict=True)
    if blob.parent != receipt.parent or headers_dir.parent != receipt.parent or target != blob:
        raise ValueError('target blob and sealed headers must belong to the same receipt directory')
    if out == headers_dir or headers_dir in out.parents:
        raise ValueError('cannot overwrite blob-sealed source headers')
    hashes = valid_hashes(seal)
    if digest(target) != seal['blob_sha256']:
        raise ValueError('target blob SHA256 does not match its ABI receipt')
    sources = {}
    for name in HEADERS:
        source = headers_dir / name
        data = source.read_bytes()
        if hashlib.sha256(data).hexdigest() != hashes[name]:
            raise ValueError(f'sealed {name} SHA256 does not match target blob receipt')
        sources[name] = data
    # Never copy ANY ABI header from the mutable LKL worktree. An interrupted
    # write causes the final hash check below to fail rather than a bad link.
    out.mkdir(parents=True, exist_ok=True)
    for name in HEADERS:
        staged = out / name
        if not staged.exists() or digest(staged) != hashes[name]:
            staged.write_bytes(sources[name])
        if digest(staged) != hashes[name]:
            raise ValueError(f'staged {name} SHA256 differs from target blob receipt')
    (out / 'abi-seal.json').write_bytes(receipt.read_bytes())
    print(f'PS5 core ABI SEALED blob={target} sha256={seal["blob_sha256"]}')
    for name in HEADERS:
        print(f'PS5 core ABI SEALED {name} sha256={hashes[name]} staged={out / name}')


if __name__ == '__main__':
    try:
        if len(sys.argv) == 4 and sys.argv[1] not in ('--verify-staged', '--verify-gpu-ops'):
            stage(*sys.argv[1:])
        elif len(sys.argv) == 4 and sys.argv[1] == '--verify-staged':
            verify_staged(*sys.argv[2:])
        elif len(sys.argv) == 4 and sys.argv[1] == '--verify-gpu-ops':
            verify_gpu_ops(*sys.argv[2:])
        else:
            raise ValueError(__doc__)
    except (OSError, KeyError, TypeError, ValueError, json.JSONDecodeError) as error:
        raise SystemExit(f'PS5 core ABI SEAL REFUSED: {error}') from error
