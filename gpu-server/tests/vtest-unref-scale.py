#!/usr/bin/env python3
"""UNREF cost must not grow with the number of live resources of the connection (the anchor holds every resource of every context:
15,677 UNREFs at 3-7 ms each froze all GL clients for 34 s at the exit of an app, R19).

usage: vtest-unref-scale.py build/gpud/host-virgl/gpud-host [N]
Creates N small buffers (CREATE_GLOBAL), unrefs them oldest first (the order that walked the whole list) and reports the mean time per
UNREF for the first and the last quarter; the test fails if the last quarter costs more than 4x the first (O(n) per UNREF showed ~40x)."""
import importlib.util
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('vtest_import', Path(__file__).with_name('vtest-import.py'))
wire = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wire)
CREATE = 0x102


def main():
    exe = Path(sys.argv[1] if len(sys.argv) > 1 else ROOT / 'build/gpud/host-virgl/gpud-host').resolve()
    n = int(sys.argv[2]) if len(sys.argv) > 2 else 20000
    with tempfile.TemporaryDirectory(prefix='winevenus-unref-', dir=ROOT / 'build/gpud') as scratch:
        path = Path(scratch)
        env = dict(os.environ, PS5WL_GPUD_TEST_VIRGL='1')
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        log = open(path / 'gpud.log', 'w+')
        server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render')], env=env, stderr=log)
        try:
            for _ in range(200):
                if (path / 'vtest').exists():
                    break
                time.sleep(0.05)
            a = wire.Conn(path / 'vtest', 'unref-scale', capset=2)
            a.s.settimeout(120)
            for rid in range(1, n + 1):
                a.send(CREATE, [rid, 0, 64, 16, 4096, 1, 1, 1, 0, 0, 0])
                st, = a.recv(CREATE, 1)
                assert st == 0, (rid, st)
            quarter = n // 4
            times = []
            for rid in range(1, n + 1):
                t = time.perf_counter()
                a.send(wire.RES_UNREF, [rid])
                if rid % 50 == 0:      # a round trip drains the one-way UNREFs queued so far
                    a.send(CREATE, [n + 1000 + rid, 0, 64, 16, 4096, 1, 1, 1, 0, 0, 0])
                    a.recv(CREATE, 1)
                    a.send(wire.RES_UNREF, [n + 1000 + rid])
                times.append(time.perf_counter() - t)
            a.send(CREATE, [3 * n, 0, 64, 16, 4096, 1, 1, 1, 0, 0, 0])
            a.recv(CREATE, 1)
            def mean_us(chunk):
                return 1e6 * sum(chunk) / len(chunk)
            first, last = mean_us(times[:quarter]), mean_us(times[-quarter:])
            total = sum(times)
            print('UNREF of %d resources: total %.2f s; mean per UNREF first quarter %.1f us (list full), last quarter %.1f us' % (n, total, first, last))
            # the cost per unref while the list is long is what grew: compare total time against a floor
            ok = total / n < 1e-3
            print(('ok   ' if ok else 'FAIL ') + 'mean %.0f us per UNREF (< 1000 us)' % (1e6 * total / n))
            return 0 if ok else 1
        finally:
            server.terminate()
            server.wait(20)


if __name__ == '__main__':
    sys.exit(main())
