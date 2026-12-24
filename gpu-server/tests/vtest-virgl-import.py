#!/usr/bin/env python3
"""Test Venus SHM -> virgl resource imports on real native gpud/vrend.

usage: vtest-virgl-import.py path-to-virgl-enabled-gpud-host
Host software GL/Vulkan is only the test stand-in, never guest acceptance.
"""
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


def run(exe):
    failures = []

    def check(name, ok):
        print(('ok   ' if ok else 'FAIL ') + name, flush=True)
        if not ok:
            failures.append(name)

    with tempfile.TemporaryDirectory(prefix='winevenus-virgl-import-', dir=ROOT / 'build/gpud') as scratch:
        path = Path(scratch)
        env = dict(os.environ)
        env['PS5WL_GPUD_TEST_VIRGL'] = '1'
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render')],
                                  env=env, stderr=subprocess.PIPE, text=True)
        fds = []
        clients = []
        try:
            for _ in range(100):
                if (path / 'vtest').exists():
                    break
                if server.poll() is not None:
                    raise RuntimeError('gpud-host exited: ' + server.stderr.read())
                time.sleep(0.05)
            exporter = wire.Conn(path / 'vtest', 'venus-exporter')
            clients.append(exporter)
            resource, fd = exporter.blob()
            fds.append(fd)
            other_resource, other_fd = exporter.blob()
            fds.append(other_fd)
            check('venus IDs use high-bit namespace', resource >= 0x80000000 and other_resource > resource)
            virgl_a = wire.Conn(path / 'vtest', 'virgl-import-a', capset=2)
            virgl_b = wire.Conn(path / 'vtest', 'virgl-import-b', capset=2)
            clients.extend((virgl_a, virgl_b))
            check('virgl renderer initialized', virgl_a.alive() and virgl_b.alive())
            check('first virgl SHM import', virgl_a.do_import(resource, 4096, fd) == 0)
            check('same-client duplicate is EEXIST', virgl_a.do_import(resource, 4096, fd) == wire.EEXIST)
            check('second virgl context shares object', virgl_b.do_import(resource, 4096, fd) == 0)
            check('different FD same ID rejected', virgl_a.do_import(resource, 4096, other_fd) == wire.EEXIST and
                  virgl_b.do_import(resource, 4096, other_fd) == wire.EEXIST)
            check('logical size above descriptor rejected',
                  virgl_a.do_import(other_resource, os.fstat(other_fd).st_size + 1, other_fd) == wire.EINVAL)
            check('foreign low-bit ID rejected', virgl_a.do_import(19, 4096, fd) == wire.EINVAL)
            virgl_a.send(wire.RES_UNREF, [resource])
            check('virgl unref retains second context', virgl_a.alive() and virgl_b.alive())
            check('different FD same ID rejected on attached context',
                  virgl_a.do_import(resource, 4096, other_fd) == wire.EINVAL)
            exporter.s.close()  # virgl refs keep their own renderer-owned FD
            check('virgl import survives exporter disconnect', virgl_b.alive())
            virgl_b.send(wire.RES_UNREF, [resource])
            # each connection has its own thread: b's round trip makes its unref land before a's import
            check('last virgl unref permits fresh import', virgl_b.alive() and virgl_a.do_import(resource, 4096, fd) == 0)
            check('all expected semantic errors preserve connection', virgl_a.alive())
            virgl_a.send(wire.RES_UNREF, [resource])
        finally:
            for client in clients:
                client.s.close()
            for fd in fds:
                os.close(fd)
            server.terminate()
            try:
                server.wait(10)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
            if server.returncode not in (0, -15):
                print('gpud-host stderr:', server.stderr.read(), file=sys.stderr)
    print('VTEST_VIRGL_IMPORT_RESULT %s (%d failed)' % ('FAIL' if failures else 'PASS', len(failures)))
    return 1 if failures else 0


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    raise SystemExit(run(Path(sys.argv[1]).resolve()))
