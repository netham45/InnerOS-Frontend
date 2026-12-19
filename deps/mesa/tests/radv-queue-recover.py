#!/usr/bin/env python3
"""Patch 0142 host test: the queue recovery of the RADV PS5 winsys (radv_ps5_queue_recover.h).

Cuts the ring, the feeder and the recovery out of radv_ps5_cs.c, the per-device lost registry out of radv_ps5_prt.c and the guilty-device selection out of radv_ps5_winsys.c, and runs them
against a fake GPU and AGC (radv-queue-recover.c): a loss injected mid-submit across four devices, the recovery, the guilty and innocent devices, the old ring and marker kept, a probe that
does not land, the kill switch, a stuck feeder, the bound on the number of recoveries.  Then checks on the sources what the model cannot:

  - the normal start-up is untouched: radv_ps5_queue_create, radv_ps5_winsys_create and radv_ps5_queue_get are byte-identical to what they were before the patch (sha256 below),
    and radv_ps5_winsys.h / radv_ps5_winsys_public.h (hashed into the RADV cache id) are unchanged;
  - the recovery is only reached from a loss: radv_ps5_queue_mark_lost arms it, the compositor and gpud call the exports; the kill switch is read at every attempt;
  - nothing of the old ring or marker is freed.

The golden hashes are those of the sources before patch 0142; a later patch that changes one of these functions on purpose updates them here.
Run the full ordered Mesa prepare first, then from the frontend root:
    python3 deps/mesa/tests/radv-queue-recover.py [--src build/mesa/sources/mesa-26.2.0]"""
import argparse
import hashlib
import re
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
WINSYS = 'src/amd/vulkan/winsys/ps5'
failures = 0

GOLDEN = {
    'radv_ps5_queue_create': '867921abaf217f6fe2cbb290cec52b83f8522e25ad211e7e234359586a78cb4c',
    'radv_ps5_winsys_create': 'c985c8164c04ac6e11ec94b2c6d562d7751950fba96fa9f0d5c0e2cb65b8e308',
    'radv_ps5_queue_get': '7b84115ef770dddb9cd822108f5ce886718580b998da43c3e8b36668b6833afe',
}
GOLDEN_FILES = {
    'radv_ps5_winsys.h': '7f3448f7aaad1c9cf2a459f45d00fb9ebccb57d1629b0867c6a57be81934a4cf',
    'radv_ps5_winsys_public.h': '9fb7331f20a92a1008147290ef5dde9258c6b64a6e51f64c973a45fcc1ede823',
}


def check(cond, what):
    global failures
    if not cond:
        failures += 1
        print('FAIL', what)


def function_body(text, name):
    m = re.search(r'^%s\(' % re.escape(name), text, re.M)
    if not m:
        return None
    start = text.index('{', m.end())
    depth = 0
    for i in range(start, len(text)):
        depth += text[i] == '{'
        depth -= text[i] == '}'
        if depth == 0:
            return text[m.start():i + 1]
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--src', default='build/mesa/sources/mesa-26.2.0')
    ap.add_argument('--cc', default='cc')
    ap.add_argument('--runs', type=int, default=3)
    args = ap.parse_args()
    winsys = Path(args.src) / WINSYS
    cs = (winsys / 'radv_ps5_cs.c').read_text()
    prt = (winsys / 'radv_ps5_prt.c').read_text()
    ws = (winsys / 'radv_ps5_winsys.c').read_text()

    ring_begin = cs.find('/* Forgets the ring records the GPU has finished with.')
    ring_end = cs.find("/* A run of a submission's words that must go to the GPU in one AGC submission:")
    feeder_begin = cs.find('/* What the AGC calls of one submission need (radv_ps5_issue_parts). */')
    feeder_end = cs.find('static VkResult\nradv_ps5_cs_submit(')
    rec_begin = cs.find('/* ---- queue recovery (patch 0142')
    rec_end = cs.find('/* ---- end queue recovery ---- */')
    lost_begin = prt.find('/* ---- per-device lost state')
    lost_end = prt.find('#if defined(__PROSPERO__)\n#include "ps5_sce.h"')
    g_begin = ws.find('#ifdef __PROSPERO__\nstatic bool\nradv_ps5_guilty_record')
    g_tail = 'simple_mtx_unlock(&radv_ps5_devices_lock);\n   return count;\n}\n'
    g_end = ws.find(g_tail, g_begin) + len(g_tail)
    check(0 <= ring_begin < ring_end < feeder_begin < feeder_end < rec_begin < rec_end, 'radv_ps5_cs.c: ring, feeder and recovery lie in this order')
    check(0 <= lost_begin < lost_end and 0 <= g_begin < g_end, 'the registry and the guilty selection are where the test cuts them')
    if failures == 0:
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            (t / 'radv-ps5-ring.inc').write_text(cs[ring_begin:ring_end])
            (t / 'radv-ps5-feeder.inc').write_text(cs[feeder_begin:feeder_end])
            (t / 'radv-ps5-recover.inc').write_text(cs[rec_begin:rec_end])
            (t / 'radv-ps5-device-lost.inc').write_text(prt[lost_begin:lost_end])
            (t / 'radv-ps5-guilty.inc').write_text(ws[g_begin:g_end])
            exe = t / 'radv-queue-recover'
            built = subprocess.run([args.cc, '-O1', '-g', '-Wall', '-Werror', '-pthread', '-I', str(winsys), '-I', tmp,
                                    str(HERE / 'radv-queue-recover.c'), '-o', str(exe)], text=True, capture_output=True)
            check(built.returncode == 0, 'compile radv-queue-recover.c:\n' + built.stderr)
            if built.returncode == 0:
                for run in range(args.runs):
                    ran = subprocess.run([str(exe)], text=True, capture_output=True, timeout=300)
                    if run == 0:
                        sys.stdout.write(ran.stdout)
                    check(ran.returncode == 0, 'radv-queue-recover run %d:\n%s%s' % (run + 1, ran.stdout[-600:], ran.stderr[-600:]))

    # the normal start-up is byte-identical, and the cache-id headers are untouched
    for name, digest in GOLDEN.items():
        body = function_body(ws, name)
        check(body is not None and hashlib.sha256(body.encode()).hexdigest() == digest, '%s is byte-identical to its pre-0142 text' % name)
    for name, digest in GOLDEN_FILES.items():
        check(hashlib.sha256((winsys / name).read_bytes()).hexdigest() == digest, '%s (hashed into the RADV cache id) is unchanged' % name)

    # the recovery is reached from a loss only; the exports exist; the kill switch is read at every attempt
    mark = function_body(ws, 'radv_ps5_queue_mark_lost')
    check(mark is not None and 'radv_ps5_queue_recovery_arm(queue)' in mark, 'radv_ps5_queue_mark_lost arms the recovery')
    check(len(re.findall(r'\bradv_ps5_queue_recover\(', cs)) >= 3, 'radv_ps5_queue_recover is defined and called by the thread and the export')
    check('radv_ps5_queue_recover(' not in ws.replace('radv_ps5_queue_recovery_arm(', ''), 'radv_ps5_winsys.c does not call the recovery directly: only the loss arms it')
    rec = cs[cs.find('/* ---- queue recovery (patch 0142'):cs.find('/* ---- end queue recovery ---- */')]
    check('getenv("PS5WL_RADV_QUEUE_RECOVERY")' in rec and rec.count('radv_ps5_recovery_enabled()') >= 2, 'the kill switch is read at every attempt and by the arm')
    check(not re.search(r'radv_ps5_memory_free\(&queue->(ring|marker_memory)\)', cs), 'the queue\'s old ring and marker are never freed')
    for sym in ('ps5wl_radv_queue_recover', 'ps5wl_radv_queue_lost', 'ps5wl_radv_queue_generation'):
        check('__attribute__((visibility("default"))) %s' % ('int ' + sym if sym != 'ps5wl_radv_queue_generation' else 'unsigned ' + sym) in rec, '%s is exported' % sym)
    check(not re.search(r'#include\s+"radv_ps5_queue_recover.h"', (winsys / 'radv_ps5_winsys.h').read_text()), 'the recovery header is not included by the hashed winsys.h')

    if failures:
        print('radv-queue-recover.py: %d failure(s)' % failures)
        sys.exit(1)
    print('radv-queue-recover.py: ok')


if __name__ == '__main__':
    main()
