#!/usr/bin/env python3
"""Host check of tools/restage.sh: a failed step stages nothing.

The real script runs in a throw-away git repository whose builders are stubs (env/run, gpu-server/build.py, make on PATH,
compositor/tools/stage-core-abi.py).  The launcher directory holds a STALE installer from an earlier build, as on a real tree.
Cases: the gpud build fails; the installer make fails (R52: the stale installer was staged); the ABI staging fails; the ABI check
fails; an older stage of the same name exists when make fails; everything succeeds.  A failed run must exit nonzero and leave neither
NEWSTAGE nor NEWSTAGE.partial; a good run stages the freshly built installer.  --mutants re-runs the cases against copies of the script
with one safeguard removed each and requires every mutant to be caught."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

SCRIPT = Path(__file__).resolve().parent / 'restage.sh'

STUB_ENV_RUN = '#!/bin/sh\nexec "$@"\n'
STUB_BUILD_PY = ('import os, sys\n'
                 'rc = int(os.environ.get("FAKE_GPUD_RC", "0")) if "--phase-hist" in sys.argv else 0\n'
                 'print("GPUD archive built sha256=fake")\n'
                 'sys.exit(rc)\n')
STUB_MAKE = ('#!/bin/sh\n'
             '# make -C launcher ps5wl-install-desktop.elf ...: a good build writes the installer outputs, a failed one writes nothing;\n'
             '# FAKE_MAKE_NOOUT=1: exit 0 without writing (a build that produced nothing new)\n'
             'rc=${FAKE_MAKE_RC:-0}\n'
             'if [ "$rc" = 0 ] && [ "${FAKE_MAKE_NOOUT:-0}" = 0 ]; then\n'
             '  echo FRESH > launcher/ps5wl-install.elf\n'
             '  for s in sha256 gpud-source-receipt.json toolchain.json; do echo fresh > launcher/ps5wl-install-desktop.elf.$s; done\n'
             '  echo "built"\n'
             'fi\n'
             'exit "$rc"\n')
STUB_ABI = ('import os, sys\n'
            'if sys.argv[1] == "--verify-staged":\n'
            '    print("PS5 core ABI VERIFIED (stub)"); sys.exit(int(os.environ.get("FAKE_VERIFY_RC", "0")))\n'
            'os.makedirs(sys.argv[3], exist_ok=True)\n'
            'open(os.path.join(sys.argv[3], "lkl_core_abi.h"), "w").write("sealed\\n")\n'
            'print("SEALED a"); print("SEALED b")\n'
            'sys.exit(int(os.environ.get("FAKE_ABI_RC", "0")))\n')

CASES = [
    # name, env, expect_ok, pre-existing stage
    ('gpud-build-fails', {'FAKE_GPUD_RC': '1'}, False, False),
    ('make-fails', {'FAKE_MAKE_RC': '2'}, False, False),
    ('make-fails-old-stage', {'FAKE_MAKE_RC': '2'}, False, True),
    ('make-ok-no-output', {'FAKE_MAKE_NOOUT': '1'}, False, False),
    ('abi-stage-fails', {'FAKE_ABI_RC': '1'}, False, False),
    ('abi-verify-fails', {'FAKE_VERIFY_RC': '1'}, False, False),
    ('good', {}, True, False),
]

STALE_RM = ('rm -f launcher/ps5wl-install.elf launcher/ps5wl-install-desktop.elf launcher/ps5wl-install-desktop.elf.sha256 '
            'launcher/ps5wl-install-desktop.elf.gpud-source-receipt.json launcher/ps5wl-install-desktop.elf.toolchain.json\n')


def pipe_make(s):
    return s.replace('step 1 env PS5WL_CORE_ABI_SEAL', 'env PS5WL_CORE_ABI_SEAL').replace('DESKTOP_BOOT_MIB=8000\n', 'DESKTOP_BOOT_MIB=8000 | tail -1\n')


# each removes one safeguard (the first: both that the R52 stage lacked); the test must fail on every one
MUTANTS = {
    'make piped to tail + stale outputs kept (the R52 form)': lambda s: pipe_make(s).replace(STALE_RM, ''),
    'stale outputs kept': lambda s: s.replace(STALE_RM, ''),
    'gpud build piped to tail': lambda s: s.replace('step 1 ./env/run python3 gpu-server/build.py ps5 --host3d --phase-hist',
                                                    './env/run python3 gpu-server/build.py ps5 --host3d --phase-hist').replace(
        "echo --draw-sections)\n", "echo --draw-sections) | tail -1\n"),
    'abi check piped to tail': lambda s: s.replace('step 1 python3 compositor/tools/stage-core-abi.py --verify-staged',
                                                   'python3 compositor/tools/stage-core-abi.py --verify-staged').replace(
        "cut -d' ' -f1)\n", "cut -d' ' -f1) | tail -1\n"),
    'step ignores the status': lambda s: s.replace('\t\texit 1\n', '\t\treturn 0\n'),
    'staged in place (no .partial)': lambda s: s.replace('T=$N.partial', 'T=$N').replace('mv $T $N\n', '').replace("trap 'rm -rf \"$T\"' EXIT\n", ''),
    'older stage kept': lambda s: s.replace('rm -rf "$N" "$T"\n', 'rm -rf "$T"\n'),
}


def make_repo(top, script_text):
    repo = top / 'repo'
    for d in ('tools', 'env', 'gpu-server', 'launcher', 'compositor/tools', 'build/ps5/compositor-session', 'base/app', 'base/mesa', 'blob', 'bin'):
        (repo / d).mkdir(parents=True, exist_ok=True)
    (repo / 'tools/restage.sh').write_text(script_text)
    (repo / 'env/run').write_text(STUB_ENV_RUN)
    (repo / 'env/run').chmod(0o755)
    (repo / 'gpu-server/build.py').write_text(STUB_BUILD_PY)
    (repo / 'compositor/tools/stage-core-abi.py').write_text(STUB_ABI)
    (repo / 'build/ps5/compositor-session/ps5wl').write_text('compositor\n')
    for name in ('libvulkan.so.1', 'libEGL.so.1.0.0', 'libGL.so.1.2.0', 'libgallium-26.2.0.so'):
        (repo / 'base/mesa' / name).write_text(name + '\n')
    (repo / 'base/app/icon').write_text('icon\n')
    (repo / 'base/source.tar').write_text('tar\n')
    (repo / 'blob/abi-seal.json').write_text('{}\n')
    (repo / 'blob/lkl-core-ps5.blob').write_text('blob\n')
    (repo / 'bin/make').write_text(STUB_MAKE)
    (repo / 'bin/make').chmod(0o755)
    git = ['git', '-C', str(repo), '-c', 'user.name=t', '-c', 'user.email=t@t']
    subprocess.run(git[:3] + ['init', '-q'], check=True)
    subprocess.run(git + ['add', '-A'], check=True)
    subprocess.run(git + ['commit', '-qm', 'fixture'], check=True)
    commit = subprocess.run(['git', '-C', str(repo), 'rev-parse', '--short=7', 'HEAD'], check=True, capture_output=True, text=True).stdout.strip()
    # an earlier build's outputs (untracked), which a failed build must never stage
    (repo / 'launcher/ps5wl-install.elf').write_text('STALE\n')
    for s in ('sha256', 'gpud-source-receipt.json', 'toolchain.json'):
        (repo / f'launcher/ps5wl-install-desktop.elf.{s}').write_text('stale\n')
    return repo, commit


def run_case(script_text, name, extra_env, expect_ok, old_stage):
    with tempfile.TemporaryDirectory() as tmp:
        repo, commit = make_repo(Path(tmp), script_text)
        stage = repo / 'build/NEW-stage'
        if old_stage:
            (stage / 'launcher').mkdir(parents=True)
            (stage / 'launcher/ps5wl-install.elf').write_text('OLDER STAGE\n')
        env = dict(os.environ, PATH=f'{repo / "bin"}:{os.environ["PATH"]}', SRC_COMMIT=commit, BASE_STAGE='base', **extra_env)
        proc = subprocess.run(['sh', 'tools/restage.sh', 'blob', 'build/NEW-stage'], cwd=repo, env=env, capture_output=True, text=True)
        partial = Path(str(stage) + '.partial')
        problems = []
        if expect_ok:
            if proc.returncode != 0:
                problems.append(f'exit {proc.returncode}: {proc.stderr.strip()[-300:]}')
            elif not (stage / 'launcher/ps5wl-install.elf').is_file() or (stage / 'launcher/ps5wl-install.elf').read_text() != 'FRESH\n':
                problems.append('the stage does not hold the freshly built installer')
            elif not (stage / 'SHA256SUMS').is_file() or not (stage / 'abi/lkl_core_abi.h').is_file():
                problems.append('stage incomplete (SHA256SUMS / abi)')
        else:
            if proc.returncode == 0:
                problems.append('exit 0 after a failed step')
            if stage.exists():
                held = stage / 'launcher/ps5wl-install.elf'
                problems.append('NEWSTAGE exists' + (f' holding {held.read_text().strip()!r}' if held.is_file() else ''))
        if partial.exists():
            problems.append('NEWSTAGE.partial left behind')
        return problems


def run_all(script_text):
    failures = {}
    for name, extra_env, expect_ok, old_stage in CASES:
        problems = run_case(script_text, name, extra_env, expect_ok, old_stage)
        if problems:
            failures[name] = problems
    return failures


def main():
    script_text = SCRIPT.read_text()
    failures = run_all(script_text)
    for name, _, _, _ in CASES:
        print(f'{name}: {"FAIL " + "; ".join(failures[name]) if name in failures else "PASS"}')
    if failures:
        return 1
    if '--mutants' in sys.argv:
        survived = 0
        for label, mutate in MUTANTS.items():
            mutant = mutate(script_text)
            if mutant == script_text:
                print(f'mutant {label}: NOT APPLIED (pattern missing)')
                survived += 1
                continue
            caught = run_all(mutant)
            print(f'mutant {label}: ' + (f'caught by {", ".join(sorted(caught))}' if caught else 'SURVIVED'))
            survived += not caught
        if survived:
            return 1
    return 0


if __name__ == '__main__':
    if shutil.which('git') is None:
        sys.exit('git is required')
    sys.exit(main())
