#!/usr/bin/env python3
"""Fail a frontend build whose shader cache ids differ from the previous release's.

Usage: shader_cache_ids.py STAGED_RELEASE_DIR
Two ids name a user's shader caches: RADV's (-Dradv-build-id, compiled into libvulkan.so.1) and the ELF
build-id of libgallium (GL, through Zink).
"""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
GALLIUM = 'libgallium-26.2.0.so'
VULKAN = 'libvulkan.so.1'
MARKER = 'Shader-cache-reset: intended'


def build_id(path):
    notes = subprocess.check_output(['readelf', '-n', str(path)], text=True)
    return re.search(r'Build ID: ([0-9a-f]+)', notes).group(1)


def radv_id():
    options = json.loads((ROOT / 'build/mesa/ps5/meson-info/intro-buildoptions.json').read_text())
    value, = (option['value'] for option in options if option['name'] == 'radv-build-id')
    return value


def previous_release():
    current = os.environ.get('GITHUB_REF_NAME')
    releases = json.loads(subprocess.check_output(
        ['gh', 'release', 'list', '--exclude-drafts', '--limit', '100', '--json', 'tagName,publishedAt'], text=True))
    # Version tags only: the repository also has a release that mirrors dependency sources.
    releases = [r for r in releases if r['tagName'].startswith('v') and r['tagName'] != current]
    return max(releases, key=lambda r: r['publishedAt'])['tagName'] if releases else None


def main():
    staged = Path(sys.argv[1])
    radv, gallium = radv_id(), build_id(staged / GALLIUM)
    print(f'RADV shader cache id {radv}')
    print(f'libgallium build-id {gallium}')
    if radv.encode() not in (staged / VULKAN).read_bytes():
        sys.exit(f'{VULKAN} does not contain the RADV id of the Mesa build directory')
    tag = previous_release()
    if tag is None:
        print('::warning::no previous frontend release to compare the shader cache ids with')
        return
    with tempfile.TemporaryDirectory(dir=os.environ.get('RUNNER_TEMP')) as directory:
        subprocess.run(['gh', 'release', 'download', tag, '--dir', directory,
                        '--pattern', GALLIUM, '--pattern', VULKAN], check=True)
        previous = Path(directory)
        changed = []
        if radv.encode() not in (previous / VULKAN).read_bytes():
            changed.append('RADV shader cache id')
        before = build_id(previous / GALLIUM)
        if before != gallium:
            changed.append(f'libgallium build-id (was {before})')
    if not changed:
        print(f'both shader cache ids equal those of {tag}')
        return
    message = f'changed since {tag}: {", ".join(changed)}'
    commit = subprocess.check_output(['git', 'log', '-1', '--format=%B'], cwd=ROOT, text=True)
    if os.environ.get('CACHE_RESET_INTENDED') == 'true' or MARKER in commit.splitlines():
        print(f'::warning::{message} (intended)')
        return
    sys.exit(f"{message}. This empties users' shader caches; if intended, add the line '{MARKER}' "
             'to the tagged commit message or set cache_reset_intended.')


if __name__ == '__main__':
    main()
