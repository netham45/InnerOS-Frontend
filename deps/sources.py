"""Resolve pinned source archives on the runner before starting the build container."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import tempfile
import sys
from urllib.error import HTTPError
from urllib.request import urlopen

ROOT = Path(__file__).resolve().parents[1]
CACHE = ROOT / '.cache/deps'
MIRROR = 'https://github.com/netham45/InnerOS-Frontend/releases/download/deps-cache'
PINS = {p['name']: p for p in json.loads((ROOT / 'deps/versions.lock.json').read_text())['dependencies']}


def verify(path, expected):
    with path.open('rb') as archive:
        actual = hashlib.file_digest(archive, 'sha256').hexdigest()
    if actual != expected:
        raise RuntimeError(f'{path}: SHA256 mismatch: expected {expected}, got {actual}')


def fetch(pin):
    archive = CACHE / pin['archive']
    if archive.exists():
        verify(archive, pin['sha256'])
        return archive
    mirror = f'{MIRROR}/{archive.name}'
    print(f'Fetching {archive.name} from {mirror}', file=sys.stderr, flush=True)
    try:
        response = urlopen(mirror, timeout=120)
    except HTTPError as exc:
        if exc.code != 404:
            raise
        exc.close()
        print(f'{archive.name} is not mirrored; fetching {pin["url"]}', file=sys.stderr, flush=True)
        response = urlopen(pin['url'], timeout=120)

    with response:
        CACHE.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=CACHE) as directory:
            temporary = Path(directory) / archive.name
            with temporary.open('wb') as output:
                shutil.copyfileobj(response, output)
            verify(temporary, pin['sha256'])
            temporary.replace(archive)
    return archive


def main():
    env = json.loads((ROOT / 'env/env.lock.json').read_text())
    sdk = json.loads((ROOT / 'toolchain/sdk.lock.json').read_text())
    sdk['archive'] = f'{sdk["name"]}-{sdk["tag"]}.zip'
    bootstrap = ('llvm_archive_key', 'spirv_translator', 'spirv_headers')
    pins = {**PINS, 'sdk': sdk, **{name: env[name] for name in bootstrap}}
    host = (*bootstrap, 'libffi', 'expat', 'wayland', 'wayland-protocols', 'pixman',
            'xkeyboard-config', 'libxkbcommon', 'libdrm', 'wlroots',
            'libltdl', 'speexdsp', 'libsndfile', 'pulseaudio')
    profiles = {
        'host-ci': host,
        'ps5-ci': (*host, 'sdk', 'linux-input-event-codes', 'zlib', 'epoll-shim',
                   'mesa', 'pacbrew-mesa', 'libepoxy', 'virglrenderer'),
    }
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('sources', choices=[*profiles, *pins], nargs='+')
    parser.add_argument('--paths', action='store_true', help='print the resolved archive paths to stdout')
    args = parser.parse_args()
    names = dict.fromkeys(name for item in args.sources for name in profiles.get(item, (item,)))
    for name in names:
        archive = fetch(pins[name])
        if args.paths:
            print(archive)


if __name__ == '__main__':
    main()
