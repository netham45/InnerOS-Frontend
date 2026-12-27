#!/usr/bin/env python3
"""Refuse a staged frontend that is not of the named build profile (env/profile.sh).

Usage: check_profile.py profiled|release STAGED_RELEASE_DIR
Looks for each recorder's log text: a profiled build has all of them, a release build none.
"""
from pathlib import Path
import sys

RECORDERS = {
    'ps5wl-compositor.elf': {
        'per-frame capture': b'pf hcpu start', 'last-gasp datagrams': b'pf gasp start', 'gpud phase histograms': b'phase-hist',
        'gpud draw sections': b'draw-sections', 'gpud slow requests': b'gpud vtest slow-submit', 'Venus timing': b'gpud venus timing enabled',
        'Venus PC sampler': b'gpud venus pc window', 'heap census': b'top-xfree', 'SDK allocator timing': b'heap-sdk-thread:',
    },
    'libvulkan.so.1': {'RADV capture': b'ps5wl_radv_pf_drain', 'heap census': b'ps5wl_alloc_site_dso_event'},
    'libgallium-26.2.0.so': {'heap census': b'ps5wl_alloc_site_dso_event'},
}
KEPT = {'ps5wl-compositor.elf': {'process heap': b'heap-slab: allocs='}, 'libvulkan.so.1': {'process heap': b'ps5wl_malloc'},
        'libgallium-26.2.0.so': {'process heap': b'ps5wl_malloc'}}


def main():
    profile, staged = sys.argv[1], Path(sys.argv[2])
    wrong, sizes = [], []
    for name in RECORDERS:
        data = (staged / name).read_bytes()
        sizes.append(f'{name} {len(data)}')
        wrong += [f'{name}: {what}' for what, text in RECORDERS[name].items() if (text in data) != (profile == 'profiled')]
        wrong += [f'{name}: {what} (missing)' for what, text in KEPT[name].items() if text not in data]
    if wrong:
        sys.exit(f'not a {profile} build: ' + ', '.join(wrong))
    print(f'{profile} build; bytes: ' + ', '.join(sizes))


if __name__ == '__main__':
    main()
