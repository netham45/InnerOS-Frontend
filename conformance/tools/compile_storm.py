#!/usr/bin/env python3
"""Measure how long one GL client's shader compiles hold up another client (gpu-server patch 0056, vrend compiles without virgl_lock).

usage: compile_storm.py GPUD_HOST_BINARY [storm_rounds=12] [probe_trips=3000] [shader_lines=200]
Starts the host gpud and runs compilestorm 'storm' (real GL client: compiles + links + draws distinct shaders) while a raw-wire probe
client sends fenced NOP SUBMIT_CMD2 batches and times each submit->fence round trip; the probe also runs alone (the baseline). The probe
is a wire client because two harness GL clients collide on resource ids (every client process counts from 1: no guest kernel here).
Build the storm client: cc conformance/tools/compilestorm.c -o build/conformance/compilestorm -lEGL -lGL -ldl
"""
import importlib.util, os, select, subprocess, sys, time
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import run

_spec = importlib.util.spec_from_file_location('vtest_import', Path(__file__).resolve().parents[2] / 'gpu-server/tests/vtest-import.py')
wire = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(wire)
SUBMIT2, SYNC_CREATE, SYNC_WAIT = 24, 19, 23


def probe(server, trips):
    conn = wire.Conn(server.vt, 'probe', capset=2)
    conn.send(SYNC_CREATE, [0, 0])
    sync, = conn.recv(SYNC_CREATE, 1)
    us = []
    for i in range(1, trips + 1):
        t0 = time.perf_counter()
        conn.send(SUBMIT2, [1, 1, 9, 1, 10, 1, 0, 0, 0] + [0] + [sync, i, 0])
        conn.send(SYNC_WAIT, [0, 60000, sync, i, 0])
        conn.recv(SYNC_WAIT, 0)
        fd = conn.recv_fd()
        ready, _, _ = select.select([fd], [], [], 60)
        assert ready, 'fence %d never retired' % i
        os.read(fd, 1)
        os.close(fd)
        us.append((time.perf_counter() - t0) * 1e6)
    conn.s.close()
    us.sort()
    stalls = [u for u in us if u > 5000]
    if os.environ.get('STORM_LIST'):
        print('  stalls (ms):', ' '.join('%.0f' % (u / 1e3) for u in stalls))
    return ('probe: %d round trips p50=%.0f p99=%.0f p99.9=%.0f max=%.0f us; stalls >5 ms: %d, total %.0f ms, of which >100 ms: %d'
            % (trips, us[len(us) // 2], us[int(len(us) * .99)], us[int(len(us) * .999)], us[-1], len(stalls), sum(stalls) / 1e3,
               len([u for u in stalls if u > 100000])))

ROOT = Path(__file__).resolve().parents[2]
CLIENT = ROOT / 'build/conformance/compilestorm'


def main():
    gpud = sys.argv[1]
    storm_n = sys.argv[2] if len(sys.argv) > 2 else '12'
    probe_n = int(sys.argv[3]) if len(sys.argv) > 3 else 3000
    lines = sys.argv[4] if len(sys.argv) > 4 else '200'
    run.GPUD = Path(gpud)
    work = ROOT / 'build/conformance/storm-w'
    work.mkdir(exist_ok=True)
    server = run.Server(work, open(work / 'gpud.log', 'wb'), False)
    server.start()
    try:
        env = run.client_env('gles-gpud', server)
        print('alone   ', probe(server, probe_n))
        storm = subprocess.Popen([str(CLIENT), 'storm', storm_n, lines], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        time.sleep(1.5)      # the storm is compiling by now
        print('vs storm', probe(server, probe_n))
        out, err = storm.communicate(timeout=900)
        print('storm   ', out.strip(), err.strip()[-300:])
    finally:
        server.stop()


main()
