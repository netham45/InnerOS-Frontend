#!/usr/bin/env python3
"""Host test: video-frame uploads (R8/RG8 planes, RGBA8/BGRA8/RGB565/R16 frames, row lengths, alignments, skips, pixel-unpack buffers, a new texture per frame) through Mesa's virgl
driver, gpud's vtest dialect and the patched vrend on Zink over lavapipe: every texel that was uploaded is read back and compared (tests/vrend-video/client.c).

  run.py --gpud PATH_TO_gpud-host --virgl-sysroot DIR [--frames 4] [--out DIR] [--icd lvp_icd.json] [--extra-ld DIR]

Built as tests/vrend-wait is (gpu-server/DESIGN.md, "How to build it"): gpud-host from `meson setup <dir> gpu-server -Dvkr_source=<virglrenderer 1.2.0 with core/patches applied> -Dvirgl_gl=true
-Dc_link_args=-rdynamic`, the sysroot Mesa 26.2.0 with deps/mesa/conformance-patches, `-Dgallium-drivers=virgl -Dllvm=disabled -Dplatforms= -Dglx=disabled -Degl=enabled -Dgles2=enabled
-Dgbm=disabled -Dglvnd=disabled` (meson >= 1.4).  Exit status 0: the client finished and no texel differed.  It does not cover the guest's virtio-gpu path (the core's resource backings
and staging): the vtest winsys uploads with TRANSFER_PUT."""
import argparse
import os
import re
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--gpud', required=True)
    ap.add_argument('--virgl-sysroot', required=True)
    ap.add_argument('--frames', type=int, default=4)
    ap.add_argument('--out')
    ap.add_argument('--icd', default='/usr/share/vulkan/icd.d/lvp_icd.json')
    ap.add_argument('--extra-ld', default='')
    ap.add_argument('--control', action='store_true', help='one expected texel is wrong on purpose: the run must FAIL (the comparison works)')
    ap.add_argument('--timeout', type=int, default=300)
    a = ap.parse_args()
    out = Path(a.out) if a.out else Path.cwd() / 'vrend-video-out'
    out.mkdir(parents=True, exist_ok=True)
    client = out / 'client'
    subprocess.run(['gcc', '-O1', '-Wall', '-Wextra', '-Werror', '-o', client, HERE / 'client.c', '-lEGL', '-lGLESv2'], check=True)
    sock, rd = out / 'vt', out / 'rd'
    for p in (sock, rd):
        p.unlink(missing_ok=True)
    srv_env = dict(os.environ, PS5WL_GPUD_TEST_VIRGL='1', EGL_PLATFORM='surfaceless', MESA_LOADER_DRIVER_OVERRIDE='zink', LIBGL_ALWAYS_SOFTWARE='1', VK_ICD_FILENAMES=a.icd)
    if a.extra_ld:
        srv_env['LD_LIBRARY_PATH'] = a.extra_ld + ':' + srv_env.get('LD_LIBRARY_PATH', '')
    log = open(out / 'server.log', 'w')
    server = subprocess.Popen([a.gpud, str(sock), str(rd)], env=srv_env, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
    try:
        for _ in range(100):
            if sock.exists():
                break
            time.sleep(0.2)
        else:
            sys.exit('gpud-host did not come up')
        env = dict(os.environ, EGL_PLATFORM='surfaceless', LIBGL_ALWAYS_SOFTWARE='1', GALLIUM_DRIVER='virpipe', VTEST_GPUD_DIALECT='1', VTEST_SOCKET_NAME=str(sock),
                   LD_LIBRARY_PATH=a.virgl_sysroot + ':' + a.extra_ld, VTEST_RES_ID_BASE='1')
        if a.control:
            env['VRENDVIDEO_CONTROL'] = '1'
        run = subprocess.run([str(client), 'V', str(a.frames)], env=env, capture_output=True, text=True, timeout=a.timeout)
        print(run.stdout, end='')
        m = re.search(r'RESULT name=V cases=(\d+) skipped=(\d+) mismatches=(\d+)', run.stdout)
        if a.control:
            if m and int(m.group(3)) > 0:
                print(f'control: {m.group(3)} mismatches found, as it must')
                return 0
            print('FAIL: the control did not trigger a mismatch')
            return 1
        if run.returncode != 0 or not m or int(m.group(1)) == 0 or int(m.group(3)) != 0:
            print('FAIL: ' + (run.stderr[-400:] if run.stderr else 'no RESULT line'))
            return 1
        print(f'vrend-video: {m.group(1)} cases ({m.group(2)} skipped), no texel differed')
        return 0
    finally:
        os.killpg(server.pid, signal.SIGTERM)
        try:
            server.wait(timeout=20)
        except subprocess.TimeoutExpired:
            os.killpg(server.pid, signal.SIGKILL)
        log.close()


if __name__ == '__main__':
    sys.exit(main())
