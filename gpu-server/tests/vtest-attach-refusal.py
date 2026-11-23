#!/usr/bin/env python3
"""A refused ATTACH_RUNS never leaves a poisoned context (G5 prep).

usage: vtest-attach-refusal.py build/gpud/host-virgl-inplace/gpud-host-inplace
The old Superposition failures began with a refused guest backing (Sony
page-table floor: OUT_OF_MEMORY) after which every later request of the
context failed and the renderer was quarantined for the rest of the session.
This drives the real gpud code, the real RAMMAP library and vrend with a fake
core whose MAP can be told to refuse with -ENOMEM (GPUD_HOST_FAILMAP_FILE),
and checks that a refusal is scoped to its one resource:

  * the refusal status is ENOMEM, nothing stays mapped, the connection lives;
  * the same resource can be attached again afterwards and works (data goes
    through the borrowed windows to guest RAM);
  * a resource that needed several RAMMAP calls and failed in the second one
    gives back the first call's windows (no half-attached resource);
  * hundreds of refused attaches leak no partial-run metadata and no budget
    (the next attach of the same shape succeeds);
  * a stream that references a resource whose backing was refused is
    rejected by vrend, and (characterized, a virglrenderer property) that
    one guest context stays in error for good; the poison never leaks into
    another context or a new connection. Hence the core must never forward
    such a stream (skip the one command, do not drop the stream);
  * UNREF of refused and attached resources leaves no window.
Host software GL is only the native fixture renderer, never guest acceptance.
"""
import errno
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('attach_runs', Path(__file__).with_name('vtest-attach-runs.py'))
ar = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ar)
wire = ar.wire
CREATE, ATTACH_RUNS, UNREF, GET_STATUS = ar.CREATE, ar.ATTACH_RUNS, ar.UNREF_GLOBAL, ar.GET_STATUS
SUBMIT_CMD, CCMD_TRANSFER3D, TO_HOST, FROM_HOST = ar.SUBMIT_CMD, ar.CCMD_TRANSFER3D, ar.TO_HOST, ar.FROM_HOST


def run(exe):
    failures = []

    def check(name, ok):
        print(('ok   ' if ok else 'FAIL ') + name, flush=True)
        if not ok:
            failures.append(name)

    with tempfile.TemporaryDirectory(prefix='winevenus-attach-refusal-', dir=ROOT / 'build/gpud') as scratch:
        path = Path(scratch)
        guest = path / 'guest-ram'
        with open(guest, 'wb') as f:
            f.truncate(ar.RAM)
        gfd = os.open(guest, os.O_RDWR)
        knob = path / 'failmap'
        knob.write_text('0 0\n')

        def arm(skip, fail):
            knob.write_text('%u %u      \n' % (skip, fail))

        env = dict(os.environ)
        env['PS5WL_GPUD_TEST_VIRGL'] = '1'
        env['GPUD_HOST_FAILMAP_FILE'] = str(knob)
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        log = open(path / 'gpud.log', 'w+')
        server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render'), str(guest)], env=env, stderr=log)
        conns = []
        try:
            for _ in range(200):
                log.seek(0)
                if 'gpud inplace ready' in log.read():
                    break
                if server.poll() is not None:
                    raise RuntimeError('gpud exited before ready')
                time.sleep(0.05)
            else:
                raise RuntimeError('gpud did not arm within 10 seconds')
            a = wire.Conn(path / 'vtest', 'refusal-ctx-a', capset=2)
            b = wire.Conn(path / 'vtest', 'refusal-ctx-b', capset=2)
            conns.extend((a, b))
            maps = lambda: [l for l in Path("/proc/%d/maps" % server.pid).read_text().splitlines() if "guest-ram" in l]
            status = ar.status
            xfer = lambda rid, size: [rid, 0, 0, 0, 0, 0, 0, 0, size, 1, 1, 0]

            def stream(conn, rid, size, direction):
                words = [ar.cmd0(CCMD_TRANSFER3D, 13)] + xfer(rid, size) + [direction]
                # the console's path: one flagged ring-0 SUBMIT_CMD2 batch; a renderer
                # rejection is reported to the next GET_LAST_SUBMIT_STATUS, not by closing the socket
                conn.send(24, [1, 1, 9, len(words), 9 + len(words), 0, 0, 0, 0] + words)
                conn.send(GET_STATUS)
                return conn.recv(GET_STATUS, 1)[0]

            # 1. one-run resource: refused, then attached on retry
            A, size = 201, 0x1000
            check('A created', status(a, CREATE, [A, 0, 64, 16, size, 1, 1, 1, 0, 0, 0]) == 0)
            base = len(maps())
            arm(0, 1)
            check('page-table-floor refusal: ATTACH_RUNS -> ENOMEM',
                  status(a, ATTACH_RUNS, [A, 1, 0, 1] + ar.run_words([(0x20000, size)])) == errno.ENOMEM)
            check('nothing stays mapped after the refusal', len(maps()) == base)
            check('connection alive', a.alive() and b.alive())
            check('the same resource attaches on retry (no stuck partial state)',
                  status(a, ATTACH_RUNS, [A, 1, 0, 1] + ar.run_words([(0x20000, size)])) == 0)
            data = ar.pattern(1, size)
            os.pwrite(gfd, data, 0x20000)
            check('TO_HOST ok', stream(a, A, size, TO_HOST) == 0)
            os.pwrite(gfd, b'\0' * size, 0x20000)
            check('FROM_HOST ok', stream(a, A, size, FROM_HOST) == 0)
            check('FROM_HOST wrote through the retried windows into guest RAM', os.pread(gfd, size, 0x20000) == data)

            # 2. multi-call resource failing in its second RAMMAP call: rolled back
            Bres, nruns = 202, 130                         # 130 scattered 16 KiB runs = 130 segments = 3 calls of <= 64
            runs = [(0x400000 + i * 0x8000, 0x4000) for i in range(nruns)]
            bsize = nruns * 0x4000
            check('multi-call buffer created', status(a, CREATE, [Bres, 0, 64, 16, bsize, 1, 1, 1, 0, 0, 0]) == 0)
            before = len(maps())
            arm(1, 1)                                      # the first call maps, the second is refused
            rc = 0
            for start in range(0, nruns, 128):
                part = runs[start:start + 128]
                rc = status(a, ATTACH_RUNS, [Bres, nruns, start, len(part)] + ar.run_words(part))
                if rc:
                    break
            check('refused in the second RAMMAP call: ENOMEM for the whole resource', rc == errno.ENOMEM)
            check('the first call\'s window was returned (no half-attached resource)', len(maps()) == before)
            check('contexts alive', a.alive() and b.alive())
            for start in range(0, nruns, 128):
                part = runs[start:start + 128]
                rc = status(a, ATTACH_RUNS, [Bres, nruns, start, len(part)] + ar.run_words(part))
            check('retry attaches all 130 runs', rc == 0 and len(maps()) > before)
            last = runs[-1][0]
            os.pwrite(gfd, ar.pattern(9, 0x4000), last)
            check('retried multi-call resource TO_HOST consumed', stream(a, Bres, bsize, TO_HOST) == 0)

            # 3. hundreds of refusals leak neither metadata nor budget
            leak = 203
            check('leak fixture created', status(a, CREATE, [leak, 0, 64, 16, 2000 * 0x1000, 1, 1, 1, 0, 0, 0]) == 0)
            arm(0, 100000)
            total = 2000
            lruns = [(0x1000000 + i * 0x1000, 0x1000) for i in range(total)]   # touching runs: one segment
            ok = True
            for _ in range(600):                           # 600 x 32 KB metadata > the 16 MiB partial cap if leaked
                rc = 0
                for start in range(0, total, 128):
                    part = lruns[start:start + 128]
                    rc = status(a, ATTACH_RUNS, [leak, total, start, len(part)] + ar.run_words(part))
                    if rc:
                        break
                ok &= rc == errno.ENOMEM
            check('600 refused attaches all answer ENOMEM (the injected one, never a metadata cap)', ok)
            arm(0, 0)
            rc = 0
            for start in range(0, total, 128):
                part = lruns[start:start + 128]
                rc = status(a, ATTACH_RUNS, [leak, total, start, len(part)] + ar.run_words(part))
            check('after the refusal storm the same shape attaches (no leaked partial bytes, budget intact)', rc == 0)

            # 4. What a stream that REFERENCES the unbacked resource does. virglrenderer 1.2.0
            # latches ctx->in_error on the first context error and never clears it
            # (vrend_renderer.c:1186; vrend_hw_switch_context refuses an errored context), so
            # one such stream permanently kills that guest context. gpud cannot repair it; the
            # core must therefore never forward a stream that touches a resource whose backing
            # was refused (it must skip that one command, not drop the whole stream: the
            # dropped stream's CREATE_OBJECTs are what later poison the context, R1001/R1008).
            C = 204
            check('C created, never attached (its backing was refused)',
                  status(a, CREATE, [C, 0, 64, 16, size, 1, 1, 1, 0, 0, 0]) == 0)
            check('a stream touching the unbacked resource is rejected by vrend with a status for that stream',
                  stream(a, C, size, TO_HOST) != 0)
            check('KNOWN HAZARD (virglrenderer): that guest context is now permanently in error',
                  stream(a, A, size, TO_HOST) != 0)
            check('the poison is confined to that one guest context: the other context works',
                  b.alive() and status(b, CREATE, [301, 0, 64, 16, size, 1, 1, 1, 0, 0, 0]) == 0
                  and status(b, ATTACH_RUNS, [301, 1, 0, 1] + ar.run_words([(0x30000, size)])) == 0
                  and stream(b, 301, size, TO_HOST) == 0)
            d = wire.Conn(path / 'vtest', 'refusal-ctx-d', capset=2)
            conns.append(d)
            check('and a new guest context (new connection) is healthy',
                  status(d, CREATE, [302, 0, 64, 16, size, 1, 1, 1, 0, 0, 0]) == 0
                  and status(d, ATTACH_RUNS, [302, 1, 0, 1] + ar.run_words([(0x32000, size)])) == 0
                  and stream(d, 302, size, TO_HOST) == 0 and stream(d, 302, size, FROM_HOST) == 0)
            # The remedy is feasible: the same stream with ONLY the offending command skipped (as
            # a same-length NOP) is accepted by vrend, the valid commands around it run, and the
            # context stays healthy. A new context e demonstrates it.
            e = wire.Conn(path / 'vtest', 'refusal-ctx-e', capset=2)
            conns.append(e)
            check('context e ready', status(e, CREATE, [303, 0, 64, 16, size, 1, 1, 1, 0, 0, 0]) == 0
                  and status(e, ATTACH_RUNS, [303, 1, 0, 1] + ar.run_words([(0x34000, size)])) == 0
                  and status(e, CREATE, [304, 0, 64, 16, size, 1, 1, 1, 0, 0, 0]) == 0)   # 304: refused, unbacked
            nop13 = [ar.cmd0(0, 13)] + [0] * 13                  # the transfer to 304, skipped
            good = [ar.cmd0(CCMD_TRANSFER3D, 13)] + xfer(303, size) + [TO_HOST]
            words = good + nop13 + good
            e.send(24, [1, 1, 9, len(words), 9 + len(words), 0, 0, 0, 0] + words)
            e.send(GET_STATUS)
            check('stream with the unbacked transfer skipped: valid commands run, status 0',
                  e.recv(GET_STATUS, 1)[0] == 0)
            check('and that context keeps working afterwards',
                  stream(e, 303, size, TO_HOST) == 0 and stream(e, 303, size, FROM_HOST) == 0)
            check('gpud and the peer connections stay alive', a.alive() and b.alive() and d.alive() and e.alive())

            # 5. cleanup leaves no window
            for rid in (A, Bres, leak, C):
                a.send(UNREF, [rid])
            b.send(UNREF, [301])
            d.send(UNREF, [302])
            e.send(UNREF, [303]); e.send(UNREF, [304])
            check('connections alive after UNREF', a.alive() and b.alive() and d.alive() and e.alive())
            for _ in range(100):
                if not maps():
                    break
                time.sleep(0.05)
            check('no window left mapped', not maps())
        finally:
            for conn in conns:
                try:
                    conn.s.close()
                except Exception:
                    pass
            server.terminate()
            try:
                server.wait(10)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
            if failures or sys.exc_info()[0] or server.returncode not in (0, -15):
                log.seek(0)
                print('gpud-host-inplace log:\n' + log.read()[-3000:], file=sys.stderr)
            os.close(gfd)
    print('VTEST_ATTACH_REFUSAL_RESULT %s (%d failed)' % ('FAIL' if failures else 'PASS', len(failures)))
    return 1 if failures else 0


def status_clear(conn):
    conn.send(GET_STATUS)
    return conn.recv(GET_STATUS, 1)[0]


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    raise SystemExit(run(Path(sys.argv[1]).resolve()))
