#!/usr/bin/env python3
"""Attach/unref accounting across connections, and the default-off on-error post-mortem (needs the log_fwd host build).

usage: vtest-resource-refs.py build/gpud/host-virgl-inplace-logfwd/gpud-host-inplace
vrend/QEMU semantics: a context's attach of a resource is a SET member (attaching twice is the same attachment; one
detach removes it).  gpud keeps one reference per (connection, resource) and destroys the vrend resource when the
last connection drops it.  Checked here on the real gpud + vrend:
  - ATTACH_GLOBAL twice -> second EEXIST; ONE UNREF removes the attachment (gpud and vrend agree: the context then
    gets 'Illegal resource', not a half-attached state)
  - the creator's UNREF while another connection still holds the resource keeps it alive (and blocks re-creating the
    same id: CREATE_GLOBAL -> EEXIST - the guest recycles ids, so every holder must be unref'd)
  - the last holder's UNREF destroys it (a later use is 'Illegal resource' with the resource NOT in the registry)
and that every 'Illegal resource N' vrend error is followed by one 'gpud postmortem res=N ...' line carrying the
registry state (exists/serial/age/creator/shape/holders, the faulting connection's attach count, recent drops).
"""
import errno
import importlib.util
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('vtest_import', Path(__file__).with_name('vtest-import.py'))
wire = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wire)
spec2 = importlib.util.spec_from_file_location('vtest_attach_runs', Path(__file__).with_name('vtest-attach-runs.py'))
ar = importlib.util.module_from_spec(spec2)
spec2.loader.exec_module(ar)
spec3 = importlib.util.spec_from_file_location('vtest_query', Path(__file__).with_name('vtest-query-roundtrip.py'))
qr = importlib.util.module_from_spec(spec3)
spec3.loader.exec_module(qr)
SUBMIT_CMD, CREATE, ATTACH_GLOBAL, ATTACH_RUNS, GET_STATUS = 6, 0x102, 0x101, 0x10A, 0x109
CUSTOM = 1 << 17


def run(exe):
    failures = []

    def check(name, ok):
        print(('ok   ' if ok else 'FAIL ') + name, flush=True)
        if not ok:
            failures.append(name)

    with tempfile.TemporaryDirectory(prefix='winevenus-refs-', dir=ROOT / 'build/gpud') as scratch:
        path = Path(scratch)
        guest = path / 'guest-ram'
        with open(guest, 'wb') as f:
            f.truncate(ar.RAM)
        env = dict(os.environ)
        env['PS5WL_GPUD_TEST_VIRGL'] = '1'
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        log = open(path / 'gpud.log', 'w+')
        server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render'), str(guest)], env=env, stderr=log, stdout=log)
        conns = []
        try:
            for _ in range(200):
                log.seek(0)
                if 'gpud inplace ready' in log.read():
                    break
                if server.poll() is not None:
                    log.seek(0)
                    raise RuntimeError('gpud exited before ready: ' + log.read())
                time.sleep(0.05)
            else:
                raise RuntimeError('gpud did not arm RAMMAP within 10 seconds')

            def conn(name):
                c = wire.Conn(path / 'vtest', name, capset=2)
                conns.append(c)
                return c

            def sync(c):
                c.send(GET_STATUS)
                return c.recv(GET_STATUS, 1)[0]

            def use_query(c, res, handle):
                """a context uses resource `res` (query object over it): vrend errors 'Illegal resource' if it is not attached"""
                words = [qr.cmd('VIRGL_CCMD_CREATE_OBJECT', 'VIRGL_OBJECT_QUERY', 4), handle, 0, 0, res]
                c.send(24, [1, 1, 9, len(words), 9 + len(words), 0, 0, 0, 0] + words)   # SUBMIT_CMD2: a decoder error is a status, not a socket close
                return sync(c)

            def pm_lines(res):
                time.sleep(0.2)
                log.seek(0)
                return [l for l in log.read().splitlines() if l.startswith('gpud postmortem res=%d ' % res)]

            def mk(c, rid, off):
                ok = ar.status(c, CREATE, [rid, 0, 64, CUSTOM, 16, 1, 1, 1, 0, 0, 0]) == 0
                return ok and ar.status(c, ATTACH_RUNS, [rid, 1, 0, 1] + ar.run_words([(off, 0x1000)])) == 0

            # --- 1. a context that never attached the resource: error + post-mortem
            a = conn('writer'); b = conn('stranger')
            check('writer creates resource 401', mk(a, 401, 0x300000))
            use_query(b, 401, 1)
            pm = pm_lines(401)
            check('stranger context error produced exactly one post-mortem line: %r' % (pm[:1],), len(pm) == 1)
            if pm:
                m = pm[0]
                check('post-mortem: resource EXISTS, created by the writer ctx, one holder (the writer)',
                      'EXISTS' in m and 'name=writer' in m and 'holders=1:' in m and 'name=writer refs=1' in m)
                check('post-mortem: the faulting connection holds NO attach of it',
                      'faulting conn attach count for it=0 (connection found)' in m)
                check('post-mortem carries serial, age and shape', re.search(r'serial=\d+ age=\d+ms', m) and 'target=0' in m)

            # --- 2. attach twice + one unref leaves gpud and vrend agreeing: detached
            c = conn('attacher')
            check('attach #1 ok', ar.status(c, ATTACH_GLOBAL, [401]) == 0)
            check('attach #2 of the same id is refused EEXIST (set semantics)', ar.status(c, ATTACH_GLOBAL, [401]) == errno.EEXIST)
            check('the attacher can use the resource (vrend has it attached)', use_query(c, 401, 1) == 0)
            c.send(wire.RES_UNREF, [401])
            check('after ONE unref the attachment is gone in vrend too (second use is a context error)',
                  sync(c) == 0 and use_query(c, 401, 2) != 0 or len(pm_lines(401)) == 2)
            check('the writer still owns/uses it (resource not destroyed by another holder leaving)', use_query(a, 401, 3) == 0)
            pm = pm_lines(401)
            check('second post-mortem names the attacher as holder-free and the writer as the only holder',
                  len(pm) == 2 and 'holders=1:' in pm[1] and 'recent drops: [' in pm[1] and 'UNREF' in pm[1] and 'faulting conn attach count for it=0' in pm[1])

            # --- 3. creator unrefs while another holder remains: alive, id not reusable; last unref destroys
            a2 = conn('creator'); h = conn('holder')
            check('creator creates 402', mk(a2, 402, 0x310000))
            check('holder attaches 402', ar.status(h, ATTACH_GLOBAL, [402]) == 0)
            a2.send(wire.RES_UNREF, [402])
            sync(a2)
            check('holder still uses 402 after the creator unref (alive: one holder left)', use_query(h, 402, 1) == 0)
            check('re-creating id 402 while a stale holder remains is refused EEXIST (the guest recycles ids: every holder must be unref\'d)',
                  ar.status(a2, CREATE, [402, 0, 64, CUSTOM, 16, 1, 1, 1, 0, 0, 0]) == errno.EEXIST)
            h.send(wire.RES_UNREF, [402])
            sync(h)
            d = conn('late-user')
            ar.status(d, ATTACH_GLOBAL, [402])
            use_query(d, 402, 1)
            pm = pm_lines(402)
            check('after the last unref the resource is NOT in the registry and the post-mortem lists both drops (last one LAST-REF): %r' % (pm[:1],),
                  len(pm) == 1 and 'NOT IN THE REGISTRY' in pm[0] and pm[0].count('UNREF') >= 2 and 'LAST-REF resource destroyed' in pm[0])
            check('server alive', server.poll() is None)
        finally:
            for x in conns:
                try:
                    x.s.close()
                except Exception:
                    pass
            server.terminate()
            try:
                server.wait(5)
            except subprocess.TimeoutExpired:
                server.kill()
    print('VTEST_RESOURCE_REFS_RESULT %s (%d failed)' % ('PASS' if not failures else 'FAIL', len(failures)))
    return 1 if failures else 0


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    raise SystemExit(run(Path(sys.argv[1]).resolve()))
