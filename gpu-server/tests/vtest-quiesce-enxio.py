#!/usr/bin/env python3
"""gpud RAMMAP retirement across DEAD, QUERY errors, and real release.

usage: vtest-quiesce-enxio.py build/gpud/<dir>/gpud-host-inplace [--old-ops] [--only CASES] [-v]

The gpud is the console's vtest.c (PS5WL_GPUD_INPLACE_TEST) with the real compositor RAMMAP
adapter and library over the fake core (compositor/tests/rammap-fake-core.h) and a model of the
core's HALT: EBUSY until the quiesce barrier is DONE and no window is live.

A. DEAD/HALT begins while windows are live and QUERY still works: the tick
   unmaps them before the vtest connection closes, and HALT succeeds.
B. g39/g43t: the core revokes every window first (QUERY -> -ENXIO). The
   frontend may forget local tokens without UNMAP only after accepted DONE.
   The pre-fix gpud (GPUD_TEST_NO_FORGET_OPS=1 in the environment: a caller whose ops lack the optional
   forget/released, which is also the pre-fix retain-and-return) retains and returns forever:
   HALT never completes and B FAILs after its 20 s bound.
D/E. the GPU-retired gate: D = GPU work in flight when HALT asks (windows retained, no UNMAP/DONE) until the winsys reports retired, then HALT completes;
   E = device lost latched: never released, even if a later report says retired.  Mutant: GPUD_TEST_NO_RETIRE_GATE=1 in the environment (the pre-gate gpud) -> D/E FAIL.
C. (--old-ops) the optional ops absent: the same trigger must give the old behaviour: log once
   "retaining guest windows", admission closed, the model HALT stays refused.
I. The old core misreports ENXIO after DEAD even with live maps; a rejected
   DONE must retain every alias. When QUERY resumes, the same session must
   drain its live maps and finish HALT without closing the connection.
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
BOUND_S = 20
OLD_OPS_WAIT_S = 6


def release_cases(kind, a, server, retire, text, check):
    """F/G/H: the per-resource release (a client's UNREF, or its exit) is refused only once the device is lost (Main's decision: UNREF runs constantly during rendering; the HALT quiesce keeps the full gate).
    F = device lost: the window of the UNREF'd resource stays mapped, quarantined, even after a later 'retired' report.  G = work in flight: released at once, as before the gate.
    H = no winsys answer (symbol absent): released at once, as before.
    Mutants: GPUD_TEST_NO_RELEASE_GATE=1 (no gate on the per-resource release) -> F FAILs; GPUD_TEST_GATE_BUSY=1 (the rejected policy: in flight also defers) -> G FAILs."""
    before = ar.mappings_of(server.pid, 'guest-ram')
    a.send(ar.UNREF_GLOBAL, [102])
    time.sleep(3)
    t = text()
    now = ar.mappings_of(server.pid, 'guest-ram')
    if kind in 'GH':
        check('%s: %s: the UNREF released the window at once (mappings %d -> %d)' % (kind, 'work in flight' if kind == 'G' else 'no GPU answer', before, now), now < before)
        check('%s: no refusal logged' % kind, 'refused: the GPU device is lost' not in t and 'quarantine id=102' not in t)
        return
    check('F: UNREF while the device is lost: the window stays mapped (mappings %d -> %d)' % (before, now), now == before)
    check('F: release of id=102 refused and quarantined', 'release of id=102 refused: the GPU device is lost' in t and 'quarantine id=102' in t)
    retire.write_text('0')
    time.sleep(OLD_OPS_WAIT_S)
    now = ar.mappings_of(server.pid, 'guest-ram')
    check('F: lost stays latched: still mapped after a later retired report (mappings %d -> %d)' % (before, now), now == before)
    check('F: the reap tick logged the quarantined window(s) of the lost device, never released', 'quarantined window(s) retained: device lost, never released' in text())


def scenario(exe, kind, check):
    with tempfile.TemporaryDirectory(prefix='winevenus-quiesce-', dir=ROOT / 'build/gpud') as scratch:
        path = Path(scratch)
        guest = path / 'guest-ram'
        with open(guest, 'wb') as f:
            f.truncate(ar.RAM)
        env = dict(os.environ)
        env['PS5WL_GPUD_TEST_VIRGL'] = '1'
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        trigger = path / ('req' if kind in 'ADEI' else 'gone')
        dead = path / 'dead'
        bad_query = path / 'bad-query'
        env['GPUD_HOST_DEAD_FILE'] = str(dead)
        env['GPUD_HOST_BAD_QUERY_FILE'] = str(bad_query)
        retire = path / 'gpu-retire'
        retire.write_text({'D': '1', 'E': '-1', 'F': '-1', 'G': '1'}.get(kind, '0'))      # the GPU's condition as the winsys would report it: 0 retired, 1 in flight, -1 lost (D, E start busy)
        env['GPUD_TEST_GPU_RETIRE_FILE'] = str(retire)
        if kind == 'C':
            env['GPUD_TEST_NO_FORGET_OPS'] = '1'
        if kind in 'DEFG' and os.environ.get('GPUD_TEST_NO_RETIRE_GATE'):
            env['GPUD_TEST_NO_RETIRE_GATE'] = '1'            # mutant: the pre-gate gpud
        if kind == 'H':
            del env['GPUD_TEST_GPU_RETIRE_FILE']            # no winsys answer at all: UNKNOWN, behaviour identical to before the gate
        result = path / 'halt-result'
        env['GPUD_HOST_HALT_REQUEST_FILE'] = str(path / 'req')
        env['GPUD_HOST_FRAME_GONE_FILE'] = str(path / 'gone')
        env['GPUD_HOST_HALT_RESULT_FILE'] = str(result)
        log = open(path / 'gpud.log', 'w+')
        server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render'), str(guest)],
                                  env=env, stderr=log)
        conns = []
        failed_before = 0

        def text():
            log.seek(0)
            return log.read()

        try:
            for _ in range(200):
                if 'gpud inplace ready' in text():
                    break
                if server.poll() is not None:
                    raise RuntimeError('gpud exited before ready: ' + text())
                time.sleep(0.05)
            else:
                raise RuntimeError('gpud did not arm RAMMAP within 10 seconds')
            a = wire.Conn(path / 'vtest', 'quiesce-%s' % kind, capset=2)
            conns.append(a)
            a.send(ar.GET_PARAM, [ar.PARAM_ATTACH_RUNS])
            check('%s: GET_PARAM 0x10A1 armed' % kind, a.recv(ar.GET_PARAM, 2) == (1, 1))
            layout = {101: [(0x21800, 0x1000)],
                      102: [(0x100000, 0x4000), (0x30400, 0x800), (0x7ff000, 0x2000)],
                      103: [(0x200000, 0x200), (0x300200, 0x200)]}
            ok = True
            for rid, runs in layout.items():
                size = sum(n for _, n in runs)
                ok &= ar.status(a, ar.CREATE, [rid, 0, 64, 16, size, 1, 1, 1, 0, 0, 0]) == 0
                for i, run_ in enumerate(runs):
                    ok &= ar.status(a, ar.ATTACH_RUNS, [rid, len(runs), i, 1] + ar.run_words([run_])) == 0
            check('%s: 3 resources (6 runs) attached' % kind, ok)
            check('%s: windows alias guest RAM in the gpud' % kind, ar.mappings_of(server.pid, 'guest-ram') > 0)
            check('%s: model HALT not complete while windows are live' % kind, not result.exists())

            if kind in 'AI':
                dead.touch()                       # DEAD before vtest EOF
            if kind == 'I':
                bad_query.touch()
            if kind not in 'FGH':
                trigger.write_text('1')
            if kind == 'I':
                deadline = time.monotonic() + 3
                while time.monotonic() < deadline and 'DONE refused rc=-16' not in text():
                    time.sleep(0.02)
                check('I: QUERY ENXIO did not authorise forgetting live exports',
                      'DONE refused rc=-16' in text() and 'forgetting' not in text())
                check('I: mappings stay live and HALT stays refused',
                      not result.exists() and ar.mappings_of(server.pid, 'guest-ram') > 0)
                bad_query.unlink()
            if kind in 'FGH':
                release_cases(kind, a, server, retire, text, check)
            elif kind == 'C':
                # A caller without the optional forget/released ops: the old behaviour, unchanged.
                time.sleep(OLD_OPS_WAIT_S)
                t = text()
                check('C: model HALT stays refused after QUERY -ENXIO (windows retained, as before)', not result.exists())
                check("C: logged once 'QUERY failed rc=-6; retaining guest windows'",
                      t.count('QUERY failed rc=-6; retaining guest windows') == 1)
                check('C: no forget path taken', 'core released guest RAM' not in t and 'after core release' not in t)
                rid = 104
                check('C: new resource created', ar.status(a, ar.CREATE, [rid, 0, 64, 16, 0x1000, 1, 1, 1, 0, 0, 0]) == 0)
                check('C: admission closed after QUERY failure (ENODEV)',
                      ar.status(a, ar.ATTACH_RUNS, [rid, 1, 0, 1] + ar.run_words([(0x400000, 0x1000)])) == errno.ENODEV)
            elif kind in 'DE':
                # D: GPU work still in flight when HALT asks: the windows are retained (no UNMAP, no DONE) until the winsys reports retired, then HALT completes.
                # E: a latched device-lost: never released, even after the marker later reports retired.
                time.sleep(OLD_OPS_WAIT_S)
                t = text()
                check('%s: model HALT refused while the GPU is not proven retired' % kind, not result.exists())
                check('%s: windows still mapped in gpud' % kind, ar.mappings_of(server.pid, 'guest-ram') > 0)
                check('%s: logged the retained-until-retired reason' % kind,
                      ('GPU work still in flight' if kind == 'D' else 'device lost is latched') in t)
                retire.write_text('0')
                time.sleep(OLD_OPS_WAIT_S)
                if kind == 'D':
                    deadline = time.monotonic() + BOUND_S
                    while time.monotonic() < deadline and not result.exists():
                        time.sleep(0.1)
                    res = result.read_text().strip() if result.exists() else ''
                    check('D: model HALT completes once the GPU is proven retired', res.startswith('HALT 0 live=0') or res.startswith('HALT 0 '))
                else:
                    check('E: lost stays latched: model HALT still refused after a later retired report', not result.exists())
                    check('E: windows still mapped after the later retired report', ar.mappings_of(server.pid, 'guest-ram') > 0)
            else:
                deadline = time.monotonic() + BOUND_S
                while time.monotonic() < deadline and not result.exists():
                    time.sleep(0.1)
                done = result.exists()
                check('%s: model HALT completes within %d s' % (kind, BOUND_S), done)
                res = result.read_text().strip() if done else ''
                print('     halt result: %r' % res)
                fields = dict(p.split('=') for p in res.split()[2:]) if done else {}
                check('%s: model HALT returned 0 with live=0 and exactly one DONE' % kind,
                      done and res.startswith('HALT 0 ') and fields.get('live') == '0' and fields.get('done_count') == '1')
                if kind in 'AI':
                    check(f'{kind}: quiesced through DEAD with live frame table and no EOF',
                          done and fields.get('gone') == '0' and 'RAMMAP HALT quiesce complete' in text()
                          and a.alive() and ar.mappings_of(server.pid, 'guest-ram') == 0)
                else:
                    check('B: core released RAM (gone=1)', done and fields.get('gone') == '1')
                    check('B: no UNMAP ctl after the release (model HALT time)',
                          done and fields.get('unmap_after_gone') == '0')
                    t = text()
                    check("B: accepted DONE before forgetting 3 windows",
                          'DONE confirmed zero exports after QUERY ENXIO: forgetting 3 windows' in t)
                    check("B: logged 'quiesce complete after core release'", 'quiesce complete after core release' in t)
                    check('B: log has no retain-and-return line', 'retaining guest windows' not in t)
                    # Admission stays closed and the client survives UNREF of forgotten resources.
                    rid = 104
                    check('B: new resource created', ar.status(a, ar.CREATE, [rid, 0, 64, 16, 0x1000, 1, 1, 1, 0, 0, 0]) == 0)
                    check('B: ATTACH_RUNS after the release refused ENODEV (admission closed)',
                          ar.status(a, ar.ATTACH_RUNS, [rid, 1, 0, 1] + ar.run_words([(0x400000, 0x1000)])) == errno.ENODEV)
                    for r in list(layout) + [rid]:
                        a.send(ar.UNREF_GLOBAL, [r])
                    check('B: connection alive after UNREF of forgotten resources', a.alive())
        finally:
            for conn in conns:
                conn.s.close()
            server.terminate()
            try:
                server.wait(10)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
            tail = text()
        if kind == 'B':
            check('B: no UNMAP ctl reached the core after the release, even during UNREF/stop',
                  'unmap_after_gone=0' in tail)
        check('%s: gpud exited cleanly' % kind, server.returncode in (0, -15))
        if (kind != 'C' and not result.exists()) or '-v' in sys.argv:
            print('gpud-host-inplace log:\n' + tail[-2500:], file=sys.stderr)


def run(exe, kinds):
    failures = []

    def check(name, ok):
        print(('ok   ' if ok else 'FAIL ') + name, flush=True)
        if not ok:
            failures.append(name)

    for kind in kinds:
        try:
            scenario(exe, kind, check)
        except Exception as exc:  # a harness fault is a failure, never a pass
            check('%s: scenario ran (%r)' % (kind, exc), False)
    print('VTEST_QUIESCE_ENXIO_RESULT %s (%d failed)' % ('FAIL' if failures else 'PASS', len(failures)))
    return 1 if failures else 0


if __name__ == '__main__':
    args = [a for a in sys.argv[1:] if a not in ('-v', '--old-ops')]
    kinds = 'C' if '--old-ops' in sys.argv else 'ABDEFGHI'
    if '--only' in args:
        i = args.index('--only')
        if i + 1 == len(args) or not args[i + 1] or set(args[i + 1]) - set(kinds):
            raise SystemExit(__doc__)
        kinds = ''.join(kind for kind in kinds if kind in args[i + 1])
        del args[i:i + 2]
    if len(args) != 1:
        raise SystemExit(__doc__)
    raise SystemExit(run(Path(args[0]).resolve(), kinds))
