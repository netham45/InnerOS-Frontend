#!/usr/bin/env python3
"""A guest texture the host GL cannot allocate is refused, not published.

usage: vtest-create-oom.py build/gpud/host-virgl/gpud-host        (a -Dvirgl_gl=true host build; surfaceless EGL, e.g. llvmpipe or Zink on lavapipe)

The console log: `radv/ps5: BO allocation failed ... sceKernelAllocateDirectMemory ... 0x80020023`, `zink: couldn't allocate memory`, and then `gpud scanout prepare ... interop_rc=8 written=0` with
the resource created and RESOURCE_CREATE_GLOBAL answered with success: Zink returns GL_OUT_OF_MEMORY from glTexStorage and nothing else, vrend never read the error, and the guest went on to attach
backing to, upload into and sample a texture that did not exist.  Here the allocation fails the way a host's does (a 2048x2048x2048 RGBA32F 3-D texture, 128 GiB):
  - the CREATE must be answered with ENOMEM (the kernel turns that into VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY for the guest), and gpud logs `gpud res create REFUSED ... errno=12`;
  - the id is not in the registry (CREATE_GLOBAL of the same id with a size GL can allocate succeeds: it would be EEXIST if the refused one had been published);
  - the connection and the renderer are unharmed: the next create succeeds and so does one that follows a second refusal."""
import errno
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('vtest_import', Path(__file__).with_name('vtest-import.py'))
wire = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wire)
CREATE = 0x102
F_RGBA8, F_RGBA32F = 67, 31
TEXTURE_2D, TEXTURE_3D = 2, 3                 # enum pipe_texture_target
BIND_SAMPLER_VIEW = 1 << 3


def status(conn, rid, target, fmt, w, h, d):
    conn.send(CREATE, [rid, target, fmt, BIND_SAMPLER_VIEW, w, h, d, 1, 0, 0, 0])
    return conn.recv(CREATE, 1)[0]


def main():
    exe = Path(sys.argv[1]).resolve()
    failures = []

    def check(name, ok, detail=''):
        print(('ok   ' if ok else 'FAIL ') + name + (' ' + str(detail) if detail else ''), flush=True)
        if not ok:
            failures.append(name)

    with tempfile.TemporaryDirectory(prefix='vtest-create-oom-') as scratch:
        path = Path(scratch)
        env = dict(os.environ)
        env['PS5WL_GPUD_TEST_VIRGL'] = '1'
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        log = open(path / 'gpud.log', 'w+')
        server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render')], env=env, stderr=log, stdout=log)
        try:
            for _ in range(200):
                if (path / 'vtest').exists():
                    break
                if server.poll() is not None:
                    log.seek(0)
                    raise RuntimeError('gpud exited before it listened: ' + log.read())
                time.sleep(0.05)
            c = wire.Conn(path / 'vtest', 'create-oom', capset=2)
            check('a 64x64 RGBA8 texture is created', status(c, 10, TEXTURE_2D, F_RGBA8, 64, 64, 1) == 0)
            st = status(c, 11, TEXTURE_3D, F_RGBA32F, 2048, 2048, 2048)
            check('a 128 GiB 3-D texture is refused with ENOMEM', st == errno.ENOMEM, 'status %d' % st)
            check('the id of the refused texture is free', status(c, 11, TEXTURE_2D, F_RGBA8, 64, 64, 1) == 0)
            st = status(c, 12, TEXTURE_3D, F_RGBA32F, 2048, 2048, 2048)
            check('and refused again', st == errno.ENOMEM, 'status %d' % st)
            check('the next texture is created', status(c, 13, TEXTURE_2D, F_RGBA8, 426, 320, 1) == 0)
            check('the connection is alive', c.alive())
            log.seek(0)
            text = log.read()
            refused = [x for x in text.splitlines() if x.startswith('gpud res create REFUSED') and 'errno=%d' % errno.ENOMEM in x]
            check('gpud logged both refusals', len(refused) == 2 and 'id=11 ' in refused[0] and 'id=12 ' in refused[1], refused)
            check('vrend said which allocation failed', 'texture storage allocation of a resource failed, GL error 0x505' in text)
            c.s.close()
        finally:
            server.terminate()
            try:
                server.wait(10)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
            if failures:
                log.seek(0)
                print('gpud log:\n' + log.read()[-4000:], file=sys.stderr)
    print('VTEST_CREATE_OOM_RESULT %s' % ('FAIL' if failures else 'PASS'))
    return 1 if failures else 0


if __name__ == '__main__':
    raise SystemExit(main())
