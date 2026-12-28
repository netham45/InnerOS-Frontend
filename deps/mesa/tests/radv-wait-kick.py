#!/usr/bin/env python3
"""Mesa 0145's proof (host test): a CPU wait on a submission asks the kick thread for its suspend point at once, so the wait does not last the kick cadence.

  deps/mesa/tests/radv-wait-kick.py [--mesa SRC]      SRC: a Mesa tree with the patch stack applied (default build/mesa/sources/mesa-26.2.0)

Cuts radv_ps5_queue_wait_seq (and its constants) out of SRC/src/amd/vulkan/winsys/ps5/radv_ps5_winsys.c and the kick thread (radv_ps5_kick_body, _start, _urgent_hint, _queue_idle)
out of radv_ps5_platform.c (the real text of the patched driver), compiles them with radv-wait-kick.c against the real radv_ps5_suspend.h (radv_ps5_kick_delay_ns, the 6 ms cadence),
runs it over a model of the console (a submission runs at the suspend point that follows it, or a refresh later), then runs the mutants (each must fail the test): the wait without the
hint, a hint at the start of the wait only, a hint made before the timeout is looked at, and a kick thread that does not look at the hint; and of 0225 (who looks now and then): a
look that does not ask, one that asks while the GPU is busy, and a GPU that never counts as having time.
Exit status 0: the test passed and every mutant was killed."""
import argparse
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
HERE = Path(__file__).resolve().parent

WAIT_START = '/* A marker that makes no progress for this long'
WAIT_END = 'bool\nradv_ps5_queue_wait_unlocked('
KICK_START = 'static bool radv_ps5_kick_urgent;'
KICK_END = '/* kick: ask the kick thread for the suspend point that follows the submission;'
# The lines of radv_ps5_submit_words the model's console_gets repeats.
SUBMIT_LINES = ('call_once(&radv_ps5_kick_once, radv_ps5_kick_start);', 'radv_ps5_kick_pending = true;\n   cnd_signal(&radv_ps5_kick_wanted);\n   mtx_unlock(&radv_ps5_kick_lock);')


def cut(text, start, end, what):
    if start not in text or end not in text:
        sys.exit(f'{what}: the text the test cuts at is not in the source (the test is stale)')
    a = text.index(start)
    b = text.index(end, a)
    return text[a:b]


def mutate(text, old, new, label):
    if old not in text:
        sys.exit(f'mutant {label}: the text it changes is not in the source (the mutant is stale)')
    return text.replace(old, new, 1)


def build_and_run(work, wait, kick, winsys, name):
    d = work / name
    d.mkdir()
    (d / 'wait.inc').write_text(wait)
    (d / 'kick.inc').write_text(kick)
    exe = d / 'test'
    cc = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-function', '-Wno-unused-variable', '-pthread', f'-I{winsys}',
          f'-DWAIT_CUT="{d / "wait.inc"}"', f'-DKICK_CUT="{d / "kick.inc"}"', '-o', str(exe), str(HERE / 'radv-wait-kick.c')]
    built = subprocess.run(cc, capture_output=True, text=True)
    if built.returncode:
        return 'compile', built.stderr
    try:
        run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired as e:
        return 'timeout', (e.stdout or b'').decode(errors='replace') if isinstance(e.stdout, bytes) else (e.stdout or '')
    return ('ok' if run.returncode == 0 else 'fail'), run.stdout + run.stderr


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--mesa', default=str(ROOT / 'build/mesa/sources/mesa-26.2.0'))
    a = p.parse_args()
    winsys = Path(a.mesa) / 'src/amd/vulkan/winsys/ps5'
    wait = cut((winsys / 'radv_ps5_winsys.c').read_text(), WAIT_START, WAIT_END, 'radv_ps5_winsys.c')
    platform = (winsys / 'radv_ps5_platform.c').read_text()
    kick = cut(platform, KICK_START, KICK_END, 'radv_ps5_platform.c')
    for line in SUBMIT_LINES:
        if line not in platform:
            sys.exit('radv_ps5_submit_words no longer asks the kick thread the way the model does (radv-wait-kick.c console_gets): ' + line.splitlines()[0])
    if 'radv_ps5_kick_urgent_hint();' not in wait:
        print('FAIL: radv_ps5_queue_wait_seq does not ask the kick thread for the suspend point (Mesa 0145 is not applied to ' + a.mesa + ')')
        return 1
    work = Path(tempfile.mkdtemp(prefix='radv-wait-kick-'))
    try:
        status, out = build_and_run(work, wait, kick, winsys, 'real')
        print(out, end='')
        if status != 'ok':
            print(f'FAIL: the real code: {status}')
            return 1
        timeout_check = '      if (now >= abs_timeout_ns)\n         return false;\n'
        hint_block = '      if (!hinted || completed != last) {\n         hinted = true;\n         radv_ps5_kick_urgent_hint();\n      }\n'
        no_look = mutate(mutate(kick, 'urgent, idle);', 'false, idle);', 'delay'), 'if (delay == 0 || radv_ps5_kick_urgent) {', 'if (delay == 0) {', 'break')
        mutants = [
            ('no hint in the wait', mutate(wait, 'radv_ps5_kick_urgent_hint();', '(void)0;', 'no hint'), kick),
            ('hint at the start of the wait only', mutate(wait, '!hinted || completed != last', '!hinted', 'once'), kick),
            ('hint made before the timeout is looked at', mutate(wait, timeout_check + hint_block, hint_block + timeout_check, 'order'), kick),
            ('kick thread does not look at the hint', wait, no_look),
            ('a look does not ask', wait, mutate(kick, 'if (radv_ps5_kick_pending && !radv_ps5_kick_urgent) {', 'if (0) {', 'look')),
            ('a look asks while the GPU is busy', wait, mutate(kick, '> RADV_PS5_KICK_SPARE_NS', '> UINT64_MAX - 1', 'busy')),
            ('the GPU never counts as having time', wait, mutate(kick, 'if (first && run >= radv_ps5_kick_begun_seq)', 'if (0)', 'spare')),
            ('a suspend point does not note what it followed', wait, mutate(kick, 'radv_ps5_kick_begun_seq = queue ?', 'radv_ps5_kick_begun_seq = 1 ? 0 : queue ?', 'no note')),
        ]
        survived = []
        for name, w, k in mutants:
            status, text = build_and_run(work, w, k, winsys, re.sub(r'\W+', '-', name))
            print(f'mutant "{name}": {"KILLED" if status != "ok" else "SURVIVED"} ({status})')
            if name == 'no hint in the wait':       # the numbers of the code before 0145, in the same model
                for line in text.splitlines():
                    if re.match(r'[12] (read-back|progress)', line):
                        print('   before 0145:', line)
            if status == 'ok':
                survived.append(name)
        if survived:
            print('FAIL: surviving mutants: ' + ', '.join(survived))
            return 1
        print('radv-wait-kick.py: the test passed and all mutants were killed')
        return 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == '__main__':
    sys.exit(main())
