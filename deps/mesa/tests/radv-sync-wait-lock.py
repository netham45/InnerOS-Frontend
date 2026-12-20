#!/usr/bin/env python3
"""Mesa 0144's proof (host test): a RADV sync wait that lasts lets go of gpud's renderer lock, with no RADV lock held, and keeps the whole of the wait.

  deps/mesa/tests/radv-sync-wait-lock.py [--mesa SRC]      SRC: a Mesa tree with the patch stack applied (default build/mesa/sources/mesa-26.2.0)

Cuts radv_ps5_sync_ready and radv_ps5_sync_wait_many out of SRC/src/amd/vulkan/winsys/ps5/radv_ps5_sync.c (the real text of the patched driver), compiles them with
radv-sync-wait-lock.c against the real radv_ps5_wait_pause.h and gpud's real fair lock and release logic, runs it, then runs the mutants (each must fail the test):
the begin without the sync lock released, the end before the sync lock is released, no begin, no end on the timeout path, a zero threshold, no slicing of the GPU wait, and no request for the
kick thread's suspend point by the any-wait (Mesa 0145).
Exit status 0: the test passed and every mutant was killed."""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
HERE = Path(__file__).resolve().parent
START = '/* Whether one wait is satisfied'
END = 'static uint64_t\nradv_ps5_export_completed('


def cut(sync_c: str) -> str:
    a = sync_c.index(START)
    b = sync_c.index(END)
    return sync_c[a:b]


def build_and_run(work: Path, extract: str, header: str, winsys: Path, name: str):
    d = work / name
    d.mkdir()
    (d / 'extract.inc').write_text(extract)
    shutil.copy(winsys / 'radv_ps5_wait_pause.h', d / 'radv_ps5_wait_pause.h')
    (d / 'radv_ps5_wait_pause.h').write_text(header)
    exe = d / 'test'
    cc = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-function', '-pthread', '-fsanitize=address,undefined', f'-I{d}', f'-I{ROOT / "gpu-server/vtest"}',
          f'-DEXTRACT="{d / "extract.inc"}"', '-o', str(exe), str(HERE / 'radv-sync-wait-lock.c')]
    built = subprocess.run(cc, capture_output=True, text=True)
    if built.returncode:
        return 'compile', built.stderr
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
    return ('ok' if run.returncode == 0 else 'fail'), run.stdout + run.stderr


def mutate(text: str, old: str, new: str, label: str) -> str:
    if old not in text:
        sys.exit(f'mutant {label}: the text it changes is not in the source (the mutant is stale)')
    return text.replace(old, new, 1)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--mesa', default=str(ROOT / 'build/mesa/sources/mesa-26.2.0'))
    a = p.parse_args()
    winsys = Path(a.mesa) / 'src/amd/vulkan/winsys/ps5'
    extract = cut((winsys / 'radv_ps5_sync.c').read_text())
    header = (winsys / 'radv_ps5_wait_pause.h').read_text()
    tmp = ROOT / '.cache/tmp'
    tmp.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='radv-sync-wait-lock-', dir=tmp))
    try:
        status, out = build_and_run(work, extract, header, winsys, 'real')
        print(out, end='')
        if status != 'ok':
            print(f'FAIL: the real code: {status}')
            return 1
        unlock_begin_lock = ('         mtx_unlock(&queue->sync_lock);\n         radv_ps5_wait_pause_begin(&pause, ps5wl_gpud_renderer_wait_begin);\n'
                             '         mtx_lock(&queue->sync_lock);\n')
        success_end = ('         mtx_unlock(&queue->sync_lock);\n         radv_ps5_wait_pause_end(&pause, ps5wl_gpud_renderer_wait_end);\n'
                       '         /* A completed Vulkan wait')
        timeout_end = ('         mtx_unlock(&queue->sync_lock);\n         radv_ps5_wait_pause_end(&pause, ps5wl_gpud_renderer_wait_end);\n         return VK_TIMEOUT;')
        mutants = [
            ('no begin', mutate(extract, 'radv_ps5_wait_pause_begin(&pause, ps5wl_gpud_renderer_wait_begin);', 'pause.tried = true;', 'no begin'), header),
            ('begin under the sync lock', mutate(extract, unlock_begin_lock, '         radv_ps5_wait_pause_begin(&pause, ps5wl_gpud_renderer_wait_begin);\n', 'begin'), header),
            ('end under the sync lock', mutate(extract, success_end, '         radv_ps5_wait_pause_end(&pause, ps5wl_gpud_renderer_wait_end);\n         mtx_unlock(&queue->sync_lock);\n         /* A completed Vulkan wait', 'end'), header),
            ('no end on the timeout path', mutate(extract, timeout_end, '         mtx_unlock(&queue->sync_lock);\n         return VK_TIMEOUT;', 'timeout'), header),
            ('threshold 0', extract, mutate(header, 'UINT64_C(20000000)', 'UINT64_C(0)', 'threshold')),
            ('no suspend point asked for by the any-wait', mutate(extract, '               radv_ps5_kick_urgent_hint();\n', '', 'hint'), header),
            ('no slicing of the GPU wait', mutate(extract, 'pause.tried ? abs_timeout_ns : MIN2(abs_timeout_ns, pause.begun_ns + RADV_PS5_WAIT_PAUSE_NS)', 'abs_timeout_ns', 'slicing'), header),
        ]
        survived = []
        for name, text, head in mutants:
            status, _ = build_and_run(work, text, head, winsys, re.sub(r'\W+', '-', name))
            print(f'mutant "{name}": {"KILLED" if status != "ok" else "SURVIVED"} ({status})')
            if status == 'ok':
                survived.append(name)
        if survived:
            print('FAIL: surviving mutants: ' + ', '.join(survived))
            return 1
        print('radv-sync-wait-lock.py: the test passed and all mutants were killed')
        return 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == '__main__':
    sys.exit(main())
