#!/usr/bin/env python3
"""Host check of the default-off blob timing (include/ps5wl_pmem.h ps5wl_pmem_blob): a gpud built with the pmem counters
(gpu-server/tests/pmem-build.sh NAME) reports 'gpud pmem blob n=... sum_us[lock_wait alloc reserve vkr publish] ...' counting every
Venus RESOURCE_CREATE_BLOB.

usage: blob-timing.py GPUD_HOST_INPLACE   -> prints the newest blob lines and BLOB_TIMING PASS|FAIL
"""
import importlib.util
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('vtest_diff', Path(__file__).with_name('vtest-diff.py'))
vd = importlib.util.module_from_spec(spec)
spec.loader.exec_module(vd)
N = 5
STEPS = re.compile(r'sum_us\[lock_wait=\d+ alloc=\d+ reserve=\d+ vkr=\d+ publish=\d+\] interval_max_us=\d+ ctx=\d+ '
                   r'steps_us\[lock_wait=\d+ alloc=\d+ reserve=\d+ vkr=\d+ publish=\d+\]')


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    exe = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix='blob-timing-', dir=ROOT / 'build/gpud') as scratch:
        d = Path(scratch)
        with open(d / 'guest-ram', 'wb') as f:
            f.truncate(64 << 20)
        env = vd.harness.server_env(os.environ)
        env['GPUD_PMEM_INTERVAL_MS'] = '200'
        with open(d / 'gpud.out', 'w') as out, open(d / 'gpud.err', 'w') as err:   # one file each: two writers of one file interleave
            p = subprocess.Popen([str(exe), str(d / 'vtest'), str(d / 'render'), str(d / 'guest-ram')], env=env, stdout=out, stderr=err)
            try:
                for _ in range(200):
                    if (d / 'vtest').exists():
                        break
                    time.sleep(0.05)
                results = [vd.blob(vd.Side('gpud', d / 'vtest')) for _ in range(N)]
                time.sleep(1.0)
            finally:
                p.terminate()
                p.wait(10)
        lines = [l.rstrip() for n in ('gpud.out', 'gpud.err') for l in open(d / n, errors='replace') if l.startswith('gpud pmem blob ')]
    print('\n'.join(lines[-2:]))
    counts = [int(m.group(1)) for l in lines for m in [re.search(r'blob n=(\d+)', l)] if m]
    ok = (all(r == [('id-nonzero', True), ('fd-size>=4096', True), ('alive', True)] for r in results)
          and counts and max(counts) == N and all(STEPS.search(l) for l in lines))
    print('BLOB_TIMING', 'PASS' if ok else 'FAIL')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
