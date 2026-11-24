#!/usr/bin/env python3
"""Host proof of the allocation census on the real gpud under a canvas-style GL load (conformance/pmem.py --census; load = tools/pmem_gl_load.c:
2 uploads + draw + flush per round, readbacks, texture create/destroy, 9 MiB uploads: the traffic of Firefox's CanvasRenderer through virgl).

  env/run python3 conformance/census_gpud_test.py

1. unmutated gpud: between the end of the warm-up and the last transfer (8,000 transfers, ~15,000 requests) the census must show NO live-byte growth at any gpud/vrend/Mesa site
   (growth < 0.25 MiB), and its live-heap total must agree with glibc's own in-use figure within 10 % (the census sees what malloc holds).
2. mutant: the per-request payload buffer is allocated per request and never freed (the leak class the R45 hunt could not name): the census must report
   a growth >= 2 MiB whose top site resolves, with addr2line on the gpud binary, to payload_get (the function that allocates the leaked block).
Prints CENSUS_GPUD_RESULT PASS only when both hold."""
import json, os, re, shutil, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
B = ROOT / 'build/pmem'


def sh(cmd, **kw):
    return subprocess.run(cmd, text=True, capture_output=True, **kw)


def build(name, tree):
    r = sh([str(ROOT / 'gpu-server/tests/pmem-build.sh'), name, str(tree)])
    if r.returncode:
        sys.exit(f'{name}: BUILD FAILED\n{r.stderr[-1500:]}')
    return r.stdout.strip().splitlines()[-1]


def mutant_tree():
    tree = B / 'mut-census-leak'
    shutil.rmtree(tree, ignore_errors=True)
    for d in ('gpu-server', 'common', 'compositor'):
        shutil.copytree(ROOT / d, tree / d, ignore=shutil.ignore_patterns('__pycache__', '*.pyc'))
    (tree / 'build').symlink_to(ROOT / 'build')
    p = tree / 'gpu-server/vtest/vtest.c'
    t = p.read_text()
    for old, new in (('#define PAYLOAD_KEEP_BYTES (1u << 20)', '#define PAYLOAD_KEEP_BYTES 0u'),
                     ('    pool->oneoff_bytes = 0;\n    free(payload);\n}', '    pool->oneoff_bytes = 0;\n    (void)payload;   /* census mutant: the per-request buffer is never freed */\n}')):
        if old not in t:
            sys.exit(f'mutant text not found: {old!r}')
        t = t.replace(old, new, 1)
    p.write_text(t)
    return tree


def run(name, gpud, expect):
    out = B / f'run-{name}'
    r = sh([str(ROOT / 'env/run'), 'python3', 'conformance/pmem.py', '--gpud', gpud, '--radv-lib', str(B / 'mesa-host-model/src/amd/vulkan/libvulkan_radeon.so'),
            '--census', '--expect', expect, '--transfers', '12000', '--warmup', '4000', '--sessions', '1', '--out', str(out)], cwd=ROOT)
    if 'PMEM_HOST_RESULT' not in r.stdout:
        sys.exit(f'{name}: pmem.py did not finish\n{r.stdout[-1500:]}{r.stderr[-800:]}')
    ro = sh([sys.executable, str(ROOT / 'tools/census-readout.py'), str(out / 'census.log'), '--from', '2', '--to', '3', '--json', '--top', '6'])
    if ro.returncode:
        sys.exit(f'{name}: census-readout failed\n{ro.stdout[-800:]}{ro.stderr[-800:]}')
    j = json.loads(ro.stdout.strip().splitlines()[-1])
    census = json.loads(sh(['python3', '-c', f'import json;print(open("{out}/result.json").read())']).stdout)
    s = [x for x in census['samples'] if 'census' in x]
    glibc_ok = all(abs(x['census'].get('heap_live_bytes', 0) - x['census'].get('glibc_in_use', 1)) <= 0.10 * x['census'].get('glibc_in_use', 1)
                   for x in s if x['census'].get('glibc_in_use', 0) > (8 << 20))
    return j, glibc_ok, out


def symbolize(gpud, pcs):
    names = []
    for pc in pcs:
        m = re.match(r'gpud-host-inplace\+0x([0-9a-f]+)', pc)
        if m:
            a = sh(['addr2line', '-f', '-e', gpud, '0x' + m.group(1)])
            names.append(a.stdout.splitlines()[0] if a.stdout else '?')
    return names


def main():
    base_gpud = str(B / 'b-new/gpud-host-inplace')
    j0, glibc_ok, _ = run('census-new', base_gpud, 'flat')
    grow0 = j0['d_live']
    print(f'unmutated: census live growth warm-up-done -> loaded {grow0 / 1048576:+.2f} MiB (limit 0.25 MiB), glibc agreement {"ok" if glibc_ok else "BAD"}')
    ok0 = grow0 < (256 << 10) and glibc_ok
    tree = mutant_tree()
    gpud = build('census-leak', tree)
    j1, _, out = run('census-leak', gpud, 'growth')
    grow1 = j1['d_live']
    top = j1['sites'][0] if j1['sites'] else None
    names = symbolize(gpud, top['pcs']) if top else []
    print(f'mutant (per-request buffer leaked): census live growth warm-up-done -> loaded {grow1 / 1048576:+.2f} MiB, top site {top and top["pcs"]} -> {names}')
    ok1 = grow1 >= (2 << 20) and any('payload_get' in n for n in names)
    print('CENSUS_GPUD_RESULT', 'PASS' if ok0 and ok1 else 'FAIL', f'unmutated_flat={ok0} mutant_named={ok1}')
    sys.exit(0 if ok0 and ok1 else 1)


main()
