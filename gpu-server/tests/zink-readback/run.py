#!/usr/bin/env python3
"""Host test of Mesa 0146 (Zink reads a texture back with one submission and one wait for the GPU): a GL client that clears a texture and reads a texel back, over and over, makes ONE
queue submission per read-back, alone and with another context keeping the queue busy, and every texel it reads is right.

  run.py --mesa-prefix DIR [--expect-submits 1] [--submit-us 4000] [--reads 100] [--out DIR] [--icd lvp_icd.json]

--mesa-prefix is the install prefix of a Mesa 26.2.0 build with `-Dgallium-drivers=zink -Dllvm=disabled -Dplatforms= -Dglx=disabled -Degl=enabled -Dgles2=enabled -Dglvnd=enabled`
(glvnd so that the system's libEGL / libGL dispatch to this Mesa through __EGL_VENDOR_LIBRARY_FILENAMES; the run that must pass has deps/mesa/patches/0146 applied), run as
the GL driver (MESA_LOADER_DRIVER_OVERRIDE=zink) over the system's lavapipe, as gpud's vrend runs it.  tests/zink-readback/readback.c clears a 64x64 texture (a GPU write in the batch
that is still open: no glFlush) and reads one texel with glReadPixels.  tests/zink-readback/layer.c is a Vulkan layer that logs every vkQueueSubmit and gives each a latency
(--submit-us: the console's GPU takes milliseconds to start a submission, deps/mesa/patches/0091), so that a read-back that makes two submissions and waits for each is twice as slow
as one that makes one, as on the console.
Phase 1: the client alone; the submissions the layer logged between the begin and the end of each glReadPixels, averaged, must be --expect-submits (1 with 0146; the Zink without it makes
2: it flushes the batch the texture was written in and waits for it, then copies and waits again).  Phase 2: the same reads while a second context (a thread of the client) keeps the queue
busy: every texel right; the mean and the 99th percentile are printed.  Exit status 0: all of that held."""
import argparse
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent


def build(out):
    layer = out / 'libps5wl_test_readback_layer.so'
    client = out / 'readback'
    subprocess.run(['gcc', '-shared', '-fPIC', '-O1', '-Wall', '-Wextra', '-Werror', '-o', layer, HERE / 'layer.c'], check=True)
    subprocess.run(['gcc', '-O1', '-Wall', '-Wextra', '-Werror', '-o', client, HERE / 'readback.c', '-lEGL', '-lGL', '-lpthread'], check=True)
    (out / 'VK_LAYER_ps5wl_test_readback.json').write_text((HERE / 'layer.json.in').read_text().replace('@LIB@', str(layer)))
    return client


def run_client(client, mode, reads, out, env):
    logf = out / f'{mode}.reads'
    p = subprocess.run([str(client), mode, str(reads), str(logf)], env=env, capture_output=True, text=True, timeout=300)
    m = re.search(r'RESULT .*', p.stdout)
    return (m.group(0) if m else 'NO RESULT: ' + (p.stdout + p.stderr)[-400:]), p.returncode, logf, p.stderr


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--mesa-prefix', required=True)
    ap.add_argument('--expect-submits', type=float, default=1.0)
    ap.add_argument('--submit-us', type=int, default=4000)
    ap.add_argument('--reads', type=int, default=100)
    ap.add_argument('--out')
    ap.add_argument('--icd', default='/usr/share/vulkan/icd.d/lvp_icd.json')
    a = ap.parse_args()
    out = Path(a.out) if a.out else Path.cwd() / 'zink-readback-out'
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    prefix = Path(a.mesa_prefix).resolve()
    libs = sorted(prefix.glob('lib*/libEGL_mesa.so.0')) + sorted(prefix.glob('lib/*/libEGL_mesa.so.0'))
    vendor = prefix / 'share/glvnd/egl_vendor.d/50_mesa.json'
    if not libs or not vendor.is_file():
        sys.exit(f'{prefix}: no libEGL_mesa.so.0 and share/glvnd/egl_vendor.d/50_mesa.json (a Mesa built with -Dglvnd=enabled and installed)')
    client = build(out)
    rblog = out / 'submits.log'
    env = dict(os.environ, EGL_PLATFORM='surfaceless', MESA_LOADER_DRIVER_OVERRIDE='zink', LIBGL_ALWAYS_SOFTWARE='1', VK_ICD_FILENAMES=a.icd, VK_LAYER_PATH=str(out),
               VK_INSTANCE_LAYERS='VK_LAYER_ps5wl_test_readback', PS5WL_TEST_RB_LOG=str(rblog), PS5WL_TEST_RB_SUBMIT_US=str(a.submit_us),
               LD_LIBRARY_PATH=str(libs[0].parent) + ':' + os.environ.get('LD_LIBRARY_PATH', ''), __EGL_VENDOR_LIBRARY_FILENAMES=str(vendor))
    ok = True
    result, rc, logf, err = run_client(client, 'read', a.reads, out, env)
    print(f'phase 1: {result}')
    renderer = re.search(r'renderer: (.*)', err)
    print(f'  GL renderer: {renderer.group(1) if renderer else "?"}')
    if rc != 0 or not re.search(r'mismatches=0 ', result):
        print('  FAIL: a texel was read back wrong, or the client failed')
        ok = False
    elif not renderer or 'zink' not in renderer.group(1).lower():
        print('  FAIL: the GL driver is not Zink')
        ok = False
    else:
        subs = [int(l.split()[0]) for l in rblog.read_text().splitlines() if l.strip()]
        reads = [tuple(int(x) for x in l.split()) for l in logf.read_text().splitlines() if l.strip()]
        counted = reads[len(reads) // 5:]    # the first fifth warms up (shaders, the first batches)
        per = [sum(1 for s in subs if t0 <= s <= t1) for t0, t1 in counted]
        mean = sum(per) / len(per)
        print(f'  submissions logged between the begin and the end of a read-back, {len(per)} counted: mean {mean:.2f}, histogram {dict((n, per.count(n)) for n in sorted(set(per)))} '
              f'(expected {a.expect_submits:g})')
        if abs(mean - a.expect_submits) > 0.05:
            print(f'  FAIL: a read-back makes {mean:.2f} submissions, not {a.expect_submits:g}')
            ok = False
    result, rc, _, _ = run_client(client, 'busy', a.reads, out, env)
    print(f'phase 2 beside a busy context: {result}')
    if rc != 0 or not re.search(r'mismatches=0 ', result):
        print('  FAIL: a texel was wrong, or the client failed')
        ok = False
    print('PASS' if ok else 'FAIL', f'(expect {a.expect_submits:g} submission(s) per read-back, out {out})')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
