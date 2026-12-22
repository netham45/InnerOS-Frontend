#!/usr/bin/env python3
"""Every RADV symbol the frontend resolves by name (ps5wl_vulkan_symbol("...")) must be on libvulkan's export list.

gpud looks up its hooks with dlsym; a name the version script (src/amd/vulkan/vulkan_ps5.sym) does not export resolves to NULL and the feature behind it is
silently off (the balloon policy checks its hooks at start and logs the missing ones).  The export list is the recipe's plus what deps/mesa/patches add: this
reads the names (and wildcards) from every vulkan_ps5.sym hunk of the patch stack, so a hook added without its export line fails here, before a release does.
Host check, no Mesa build: python3 deps/mesa/tests/gpud-radv-symbols.py
"""
import fnmatch
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[3]
exported = set()
for patch in sorted((ROOT / 'deps/mesa/patches').glob('*.patch')):
    in_sym = False
    for line in patch.read_text(errors='replace').splitlines():
        if line.startswith('+++ '):
            in_sym = line.rstrip().endswith('vulkan_ps5.sym')
        elif in_sym:
            match = re.match(r'^[+ ]\t\t([A-Za-z_0-9*\[\]-]+);$', line)
            if match:
                exported.add(match.group(1))
used = set()
for source in list((ROOT / 'gpu-server').rglob('*.c')) + list((ROOT / 'compositor/src').rglob('*.c')) + list((ROOT / 'common').rglob('*.c')):
    used.update(re.findall(r'ps5wl_vulkan_symbol\(\s*"([A-Za-z_0-9]+)"\s*\)', source.read_text(errors='replace')))
missing = sorted(name for name in used if not any(fnmatch.fnmatchcase(name, pattern) for pattern in exported))
print(f'{len(used)} resolved names, {len(exported)} export lines')
if missing:
    print('NOT EXPORTED by vulkan_ps5.sym:', ' '.join(missing))
    sys.exit(1)
for needed in ('ps5wl_radv_balloon_set_ctl', 'ps5wl_radv_balloon_lent_bytes', 'ps5wl_radv_balloon_reap', 'ps5wl_radv_balloon_reap_orphans',
               'ps5wl_radv_balloon_take_starved', 'ps5wl_radv_balloon_waiting_bytes', 'ps5wl_radv_direct_free_total'):
    if needed not in used:
        print('the balloon policy no longer resolves', needed)
        sys.exit(1)
print('ok')
