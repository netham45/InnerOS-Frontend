#!/usr/bin/env python3
"""Fail a frontend build whose shader cache ids are not the ones recorded in env/shader-cache-ids.json.

Usage: shader_cache_ids.py STAGED_RELEASE_DIR
Two ids name a user's shader caches: RADV's (-Dradv-build-id, compiled into libvulkan.so.1) and Zink's (OpenGL,
-Dzink-build-id, compiled into libgallium).  deps/mesa/cache_id.py makes them from the sources that decide what a
shader compiles to.  The recorded pair is what the last release shipped; a release that changes it on purpose says so
and commits the new pair.
"""
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
EXPECTED = 'env/shader-cache-ids.json'
GALLIUM = 'libgallium-26.2.0.so'
VULKAN = 'libvulkan.so.1'
MARKER = 'Shader-cache-reset: intended'


def built_ids():
    options = json.loads((ROOT / 'build/mesa/ps5/meson-info/intro-buildoptions.json').read_text())
    values = {option['name']: option['value'] for option in options}
    return {'radv': values['radv-build-id'], 'zink': values['zink-build-id']}


def main():
    staged = Path(sys.argv[1])
    actual = built_ids()
    print(f"RADV shader cache id {actual['radv']}")
    print(f"Zink shader cache id {actual['zink']}")
    for name, library in (('radv', VULKAN), ('zink', GALLIUM)):
        if not actual[name] or actual[name].encode() not in (staged / library).read_bytes():
            sys.exit(f'{library} does not contain the {name} id of the Mesa build directory')
    expected = json.loads((ROOT / EXPECTED).read_text())
    changed = [f'{name} is {value}, recorded {expected[name]}'
               for name, value in actual.items() if value != expected[name]]
    if not changed:
        print(f'both shader cache ids equal those in {EXPECTED}')
        return
    message = '; '.join(changed)
    commit = subprocess.check_output(['git', 'log', '-1', '--format=%B'], cwd=ROOT, text=True)
    if os.environ.get('CACHE_RESET_INTENDED') == 'true' or MARKER in commit.splitlines():
        print(f'::warning::{message} (intended: record the new ids in {EXPECTED})')
        return
    sys.exit(f"{message}. This empties users' shader caches; if intended, add the line '{MARKER}' to the "
             f'tagged commit message (or set cache_reset_intended) and record the new ids in {EXPECTED}.')


if __name__ == '__main__':
    main()
