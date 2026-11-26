#!/usr/bin/env python3
"""Host test for deps/mesa/patches/0024 (zink must not link, bind or draw with a pipeline library whose creation failed).
PS5 R4s4ra B2: after RADV refused shader BOs, a failed library creation left VK_NULL_HANDLE in the library list of the combined pipeline and
radv_CreateGraphicsPipelines dereferenced it (SIGSEGV at 0x118).  Here lavapipe stands in for RADV and failpipe.c (a libvulkan.so.1 shim) fails a burst
of 5 consecutive library creations out of every 14 with VK_ERROR_OUT_OF_DEVICE_MEMORY (zink retries OOM 5 times, so a burst is a real failure).
usage: env/run python3 deps/mesa/tests/zink-gpl-library-failure.py OLD_SYSROOT NEW_SYSROOT   (zink sysroots: build/conformance/mesa-zink/sysroot layout;
OLD = without 0024, NEW = with it).  Expect: OLD loses the GPU host at least once (Crash), NEW never does and logs 'ZINK: no pipeline for this state'.
"""
import os, shutil, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'conformance'))
import run  # noqa: E402

FILTER = 'dEQP-GLES3.functional.fragment_ops.blend.default_framebuffer.rgb'


def shim(tmp):
    lib = tmp / 'shim'
    lib.mkdir()
    subprocess.run(['cc', '-O1', '-shared', '-fPIC', '-Wl,-soname,libvulkan.so.1', '-I' + str(ROOT / 'build/mesa/sources/mesa-26.2.0/include'),
                    '-o', str(lib / 'libvulkan.so.1'), str(Path(__file__).with_name('failpipe.c')), '-ldl'], check=True)
    return lib


def one(sysroot, tmp, label, lib):
    run.ZINK = Path(sysroot)
    orig = run.server_env

    def senv(base):
        e = orig(base)
        e['LD_LIBRARY_PATH'] = str(lib) + ':' + e['LD_LIBRARY_PATH']
        e.update(FAILPIPE_REAL=str(run.VKLOADER / 'libvulkan.so.1'), FAILPIPE_EVERY='14', FAILPIPE_BURST='5', ZINK_DEBUG='optimal_keys,gpl,noshobj')
        return e
    run.server_env = senv
    out = tmp / label
    try:
        old_argv = sys.argv
        sys.argv = ['run.py', 'gles-GPU host', 'gles3', '--inplace', '--filter', FILTER, '--jobs', '1', '--batch', '40', '--timeout', '120', '--out', str(out)]
        try:
            run.main()
        except SystemExit:
            pass
        sys.argv = old_argv
    finally:
        run.server_env = orig
    log = (out / 'w0/GPU host.log').read_text(errors='replace')
    summary = (out / 'summary.txt').read_text() if (out / 'summary.txt').exists() else ''
    crashes = int(summary.split('Crash=')[1].split()[0]) if 'Crash=' in summary else 0
    return crashes, log.count('ZINK: no pipeline for this state'), log.count('injected')


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    with tempfile.TemporaryDirectory(prefix='zink-gpl-', dir=ROOT / 'build') as t:
        tmp = Path(t)
        lib = shim(tmp)
        oc, om, oi = one(sys.argv[1], tmp, 'old', lib)
        nc, nm, ni = one(sys.argv[2], tmp, 'new', lib)
    print('old: crash=%d no-pipeline-msgs=%d injected=%d | new: crash=%d no-pipeline-msgs=%d injected=%d' % (oc, om, oi, nc, nm, ni))
    if not oi or not ni:
        raise SystemExit('FAIL: no library creation was failed (GPL not in use?)')
    if oc < 1:
        raise SystemExit('FAIL: the old zink did not crash: the failure is not reproduced')
    if nc != 0 or nm < 1:
        raise SystemExit('FAIL: the patched zink crashed or did not report the dropped pipeline')
    print('PASS')


main()
