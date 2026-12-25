#!/usr/bin/env python3
"""Failing mutants of the snapshot retirement proofs (gpu-server/vtest/vtest.c virgl_native_ready_snap and its callers).

Each mutant breaks one rule in a private copy of the tree, builds the native gpud-host with real vrend and the slow-fence hook, and
vtest-snapshot-proof.py MUST then fail on one of its checks (a build error does not count).  The unmodified tree must pass first.

usage: snapshot-proof-mutants.py --vkr-source DIR --work DIR [-j N] [name ...]
  DIR for --vkr-source is the patched virglrenderer 1.2.0 tree gpu-server/build.py prepares (build/gpud/sources/virglrenderer-1.2.0)."""
import argparse, concurrent.futures, os, shutil, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
VT = 'gpu-server/vtest/vtest.c'

# name -> ([(old, new)], what the test must notice)
MUTANTS = {
    'early_release': ([("    if (c->virgl_covered_seq >= snap)\n        return VR_PROOF_DONE;", "    if (1)\n        return VR_PROOF_DONE;")],
                      'a proof that returns DONE without waiting for the GPU work it follows (check early)'),
    'snapshot_zero': ([("        c->virgl_retire.snap = c->virgl_work_seq;", "        c->virgl_retire.snap = 0;")],
                      'a snapshot that forgets the work started before the request (check early)'),
    'importer_skipped': ([("return r->references == 1 ? virgl_retire_ref(c, ref, true) : VR_PROOF_PENDING;", "return virgl_retire_ref(c, ref, true);")],
                         'an owner release that does not wait for an importer\'s reference (check importers)'),
    'moving_snapshot': ([("virgl_native_ready_snap(c, c->virgl_retire.snap)", "virgl_native_ready(c)")],
                        'a proof that chases the newest work of a stream that keeps submitting (check continuous)'),
    'marker_not_credited': ([("        if (c->virgl_proof_fence_seq > c->virgl_covered_seq)\n            c->virgl_covered_seq = c->virgl_proof_fence_seq;\n", "")],
                            'a retired marker that covers nothing (check early/idle)'),
    'list_snapshot_zero': ([(".snap = virgl_rlist_position(c, p[5 + 3 * i]) };", ".snap = 0 };")],
                           'a proof list that forgets the work started before it (check list)'),
    'list_snapshot_shared': ([(".snap = virgl_rlist_position(c, p[5 + 3 * i]) };", ".snap = virgl_rlist_position(c, 1) };")],
                             'a later entry of a proof list that takes the snapshot of an earlier one (check list)'),
    'list_after_ignored': ([(".snap = virgl_rlist_position(c, p[5 + 3 * i]) };", ".snap = c->virgl_work_seq };")],
                           'an entry that found no room earlier and waits for the work started since (check list)'),
}


def build_and_run(name, mutation, vkr, work):
    tree = work / name
    shutil.rmtree(tree, ignore_errors=True)
    tree.mkdir(parents=True)
    for d in ('gpu-server', 'common'):
        shutil.copytree(ROOT / d, tree / d, ignore=shutil.ignore_patterns('__pycache__'))
    (tree / 'build/gpud').mkdir(parents=True)
    if mutation:
        path = tree / VT
        text = path.read_text()
        for old, new in mutation:
            if old not in text:
                return name, 'BUILD', 'mutation target not found: %r' % old[:60]
            text = text.replace(old, new, 1)
        path.write_text(text)
    opts = [f'-Dvkr_source={vkr}', '-Dvirgl_gl=true', f'-Ddata_root={tree}/data', '--buildtype=debugoptimized',
            '-Dc_args=-DPS5WL_GPUD_RES_TRACE=0 -DPS5WL_GPUD_TEST_SLOW_GL_FENCE=1']
    for cmd in (['meson', 'setup', 'b', 'gpu-server', *opts], ['ninja', '-C', 'b', 'gpud-host']):
        r = subprocess.run(cmd, cwd=tree, capture_output=True, text=True)
        if r.returncode:
            return name, 'BUILD', r.stdout[-400:] + r.stderr[-800:]
    r = subprocess.run([sys.executable, 'gpu-server/tests/vtest-snapshot-proof.py', 'b/gpud-host'], cwd=tree, capture_output=True, text=True, timeout=600)
    verdict = 'PASS' if r.returncode == 0 else 'FAIL'
    detail = (r.stdout + r.stderr).strip().splitlines()
    msg = next((l for l in reversed(detail) if 'Error' in l or l.startswith('PASS idle')), detail[-1] if detail else '')
    shutil.rmtree(tree, ignore_errors=True)
    return name, verdict, msg


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--vkr-source', required=True)
    ap.add_argument('--work', required=True)
    ap.add_argument('-j', type=int, default=2)
    ap.add_argument('names', nargs='*')
    a = ap.parse_args()
    work, vkr = Path(a.work).resolve(), Path(a.vkr_source).resolve()
    names = a.names or list(MUTANTS)
    name, verdict, msg = build_and_run('unmodified', None, vkr, work)
    print(f'unmodified: {verdict} {msg}')
    if verdict != 'PASS':
        return 1
    bad = 0
    with concurrent.futures.ThreadPoolExecutor(a.j) as pool:
        for name, verdict, msg in pool.map(lambda n: build_and_run(n, MUTANTS[n][0], vkr, work), names):
            ok = verdict == 'FAIL'
            bad += not ok
            print(f'{"killed " if ok else "SURVIVED/" + verdict} {name}: {MUTANTS[name][1]} -> {msg}')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
