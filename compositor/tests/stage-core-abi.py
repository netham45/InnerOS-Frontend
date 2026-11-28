#!/usr/bin/env python3
"""Exercise ABI staging from a caller outside the extracted release directory."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile

STAGER = Path(__file__).resolve().parents[1] / 'tools/stage-core-abi.py'
HEADERS = ('lkl_core_abi.h', 'lkl_bridge_abi.h')


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(cwd, *args, check=True):
    return subprocess.run([sys.executable, STAGER, *args], cwd=cwd, check=check,
                          capture_output=True, text=True)


def main():
    with tempfile.TemporaryDirectory() as tmp:
        cwd = Path(tmp) / 'caller'
        release = cwd / 'extracted-release'
        headers = release / 'include'
        headers.mkdir(parents=True)
        blob = release / 'lkl-core-ps5.blob'
        blob.write_bytes(b'frozen blob\n')
        for name in HEADERS:
            (headers / name).write_text(f'/* sealed {name} */\n')
        # Matching names in the caller's directory must not be used.
        (cwd / blob.name).write_bytes(blob.read_bytes())
        (cwd / headers.name).mkdir()
        receipt = release / 'abi-seal.json'
        seal = dict(blob=blob.name, headers_dir=headers.name, blob_sha256=sha(blob),
                    headers={name: sha(headers / name) for name in HEADERS})
        out = cwd / 'staged'
        for paths in ({}, {'blob': str(blob), 'headers_dir': str(headers)}):
            receipt.write_text(json.dumps(seal | paths))
            run(cwd, receipt.relative_to(cwd), blob.relative_to(cwd), out)
            assert (out / receipt.name).read_bytes() == receipt.read_bytes()
            for name in HEADERS:
                assert (out / name).read_bytes() == (headers / name).read_bytes()
            run(cwd, '--verify-staged', out, seal['blob_sha256'])

        # Relative paths must not bypass the release-directory or hash checks.
        refused = cwd / 'refused'
        receipt.write_text(json.dumps(seal | {'headers_dir': '../include'}))
        result = run(cwd, receipt, blob, refused, check=False)
        assert result.returncode != 0 and 'receipt directory' in result.stderr, result.stderr
        assert not refused.exists()
        receipt.write_text(json.dumps(seal))
        (headers / HEADERS[0]).write_text('tampered header\n')
        result = run(cwd, receipt, blob, refused, check=False)
        assert result.returncode != 0 and 'SHA256' in result.stderr, result.stderr
        assert not refused.exists()


if __name__ == '__main__':
    main()
