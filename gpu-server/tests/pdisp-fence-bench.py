#!/usr/bin/env python3
"""Fence-retire latency of a light client while heavy clients keep the renderer lock busy, on the real gpud (vtest.c) + vrend (host software GL).

usage: pdisp-fence-bench.py <gpud-host-inplace built with -Dphase_hist=true> [--heavy N] [--seconds S] [--clears K] [--json out]

One light client submits a tiny fenced stream every PROBE_MS and times submit -> sync doorbell readable (what the core's SYNC_WAIT pipe byte does); N heavy clients loop fenced streams of K full-size clears.
It measures gpud's own structure (virgl_lock queueing, the retire path); host software GL stands in for the GPU, so the absolute numbers are NOT PS5 numbers.
Output: one JSON line per run with the probe's p50/p90/p99/max (us), the heavy clients' fence p50/p99 and rate, and gpud's own `phase-hist` lines (lock queue, fence retire, poll wakes)."""
import argparse, array, importlib.util, json, os, select, socket, struct, subprocess, sys, tempfile, threading, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).parent


def load(name, fn):
    spec = importlib.util.spec_from_file_location(name, HERE / fn)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


wire = load('vtest_import', 'vtest-import.py')
ar = load('vtest_attach_runs', 'vtest-attach-runs.py')
qr_src = (HERE / 'vtest-query-roundtrip.py').read_text()
proto = (ROOT / 'build/gpud/sources/virglrenderer-1.2.0/src/virgl_protocol.h').read_text()
import re
enum = proto[proto.index('enum virgl_context_cmd'):]
enum = enum[:enum.index('};')]
CCMD = {n: i for i, n in enumerate(re.findall(r'VIRGL_CCMD_[A-Z0-9_]+', enum))}
OBJ = re.search(r'enum virgl_object_type \{(.*?)\};', proto, re.S).group(1)
OBJ = {n: i for i, n in enumerate(re.findall(r'VIRGL_OBJECT_[A-Z0-9_]+', OBJ))}
SUBMIT_CMD, CREATE, GET_STATUS = 6, 0x102, 0x109


def cmd(op, obj, length):
    return CCMD[op] | (OBJ[obj] << 8 if obj else 0) | (length << 16)


def fbits(f):
    return struct.unpack('<I', struct.pack('<f', f))[0]


class Client:
    def __init__(self, path, name, rid, w, h):
        self.c = wire.Conn(path, name, capset=2)
        self.value = 0
        self.c.send(19, [0, 0])
        self.sync = self.c.recv(19, 1)[0]
        fmt, bind = 1, 0x2 | 0x8                      # B8G8R8A8, render target | sampler view
        assert ar.status(self.c, CREATE, [rid, 2, fmt, bind, w, h, 1, 1, 0, 0, 0]) == 0
        self.setup = [cmd('VIRGL_CCMD_CREATE_OBJECT', 'VIRGL_OBJECT_SURFACE', 5), 1, rid, fmt, 0, 0,
                      cmd('VIRGL_CCMD_SET_FRAMEBUFFER_STATE', None, 3), 1, 0, 1]
        self.clear = [cmd('VIRGL_CCMD_CLEAR', None, 8), 0x4, fbits(0.25), fbits(0.5), fbits(0.75), fbits(1.0), 0, 0, 0]
        self.first = True

    def fenced(self, nclears):
        """submit a fenced stream; returns the seconds from the send to the doorbell becoming readable"""
        words = (self.setup if self.first else []) + self.clear * nclears
        self.first = False
        self.value += 1
        v = self.value
        off = 1 + 8
        so = off + len(words)
        p = [1, 1, off, len(words), so, 1, 0, 0, 0] + words + [self.sync, v & 0xffffffff, v >> 32]
        c = self.c
        t0 = time.perf_counter()
        c.send(24, p)
        c.send(23, [0, 5000, self.sync, v & 0xffffffff, v >> 32])
        c.recv(23, 0)
        data, anc, flags, _ = c.s.recvmsg(1, socket.CMSG_SPACE(4))
        fds = array.array('i')
        fds.frombytes(anc[0][2])
        fd = fds[0]
        ready = select.select([fd], [], [], 5)[0]
        t1 = time.perf_counter()
        os.close(fd)
        if not ready:
            raise RuntimeError('fence timeout')
        return t1 - t0


def pct(v, p):
    v = sorted(v)
    return v[min(len(v) - 1, int(len(v) * p / 100))] if v else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('exe')
    ap.add_argument('--heavy', type=int, default=0)
    ap.add_argument('--seconds', type=float, default=6)
    ap.add_argument('--clears', type=int, default=12)
    ap.add_argument('--probe-ms', type=float, default=3)
    ap.add_argument('--size', default='1920x1080')
    ap.add_argument('--json')
    ap.add_argument('--label', default='')
    ap.add_argument('--expect-lock-stats', action='store_true', help='fail unless gpud printed a virgl-lock line with acquisitions, hold time, busy_permille and retire polls > 0 (needs -Dphase_hist=true and GPUD_PHASE_HIST_INTERVAL_MS)')
    a = ap.parse_args()
    W, H = map(int, a.size.split('x'))
    with tempfile.TemporaryDirectory(prefix='pdisp-bench-', dir=ROOT / 'build/pdisp-host') as scratch:
        path = Path(scratch)
        guest = path / 'guest-ram'
        with open(guest, 'wb') as f:
            f.truncate(ar.RAM)
        env = dict(os.environ)
        env['PS5WL_GPUD_TEST_VIRGL'] = '1'
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        log = open(path / 'gpud.log', 'w+')
        server = subprocess.Popen([a.exe, str(path / 'vtest'), str(path / 'render'), str(guest)], env=env, stderr=log)
        try:
            for _ in range(200):
                log.seek(0)
                if 'gpud inplace ready' in log.read():
                    break
                if server.poll() is not None:
                    log.seek(0)
                    raise RuntimeError('gpud exited: ' + log.read()[-2000:])
                time.sleep(0.05)
            light = Client(path / 'vtest', 'light', 301, 64, 64)
            heavies = [Client(path / 'vtest', 'heavy%d' % i, 400 + i, W, H) for i in range(a.heavy)]
            for h in heavies:
                h.fenced(1)
            light.fenced(1)
            stop = threading.Event()
            hres = [[] for _ in heavies]

            def heavy_loop(h, out):
                while not stop.is_set():
                    out.append(h.fenced(a.clears))

            ths = [threading.Thread(target=heavy_loop, args=(h, o)) for h, o in zip(heavies, hres)]
            for t in ths:
                t.start()
            probe = []
            end = time.perf_counter() + a.seconds
            while time.perf_counter() < end:
                probe.append(light.fenced(1))
                time.sleep(a.probe_ms / 1000.0)
            stop.set()
            for t in ths:
                t.join()
            hall = [x for o in hres for x in o]
            res = {'label': a.label, 'heavy': a.heavy, 'clears': a.clears, 'size': a.size, 'seconds': a.seconds,
                   'probe_n': len(probe), 'probe_us': {'p50': round(pct(probe, 50) * 1e6), 'p90': round(pct(probe, 90) * 1e6), 'p99': round(pct(probe, 99) * 1e6), 'max': round(max(probe) * 1e6)},
                   'heavy_n': len(hall), 'heavy_fps': round(len(hall) / a.seconds, 1),
                   'heavy_us': {'p50': round(pct(hall, 50) * 1e6), 'p99': round(pct(hall, 99) * 1e6)} if hall else {}}
            time.sleep(0.3)
            log.seek(0)
            txt = log.read()
            res['gpud'] = [l.split('phase-hist', 1)[1].strip()[:300] for l in txt.splitlines() if 'phase-hist' in l and ('cmd=SUBMIT_CMD2' in l or ' fence n=' in l or 'virgl-lock' in l)][-4:]
            print(json.dumps(res))
            if a.expect_lock_stats:
                ok = False
                for l in txt.splitlines():
                    m = re.search(r'virgl-lock acquisitions=(\d+) .*hold_us p50=(\d+) .*busy_permille=(\d+) \| retire-poll n=(\d+)', l)
                    if m and all(int(x) > 0 for x in m.groups()):
                        ok = True
                print('LOCK_STATS', 'PASS' if ok else 'FAIL')
                if not ok:
                    sys.exit(1)
            if a.json:
                Path(a.json).write_text(json.dumps(res) + '\n')
        finally:
            server.terminate()
            try:
                server.wait(5)
            except Exception:
                server.kill()


if __name__ == '__main__':
    main()
