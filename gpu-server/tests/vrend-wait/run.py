#!/usr/bin/env python3
"""Host test of vrend 0172 + Mesa 0136: a client that pauses inside a GL call for a memory wait does not hold gpud's renderer lock, the others keep drawing, and what everyone
drew is right.

  run.py --gpud PATH_TO_gpud-host --virgl-sysroot DIR [--mode release|control] [--seconds 6] [--pause-ms 1500] [--clients 2] [--out DIR] [--tsan]

gpud-host is the host build of the real gpud with the in-process virgl renderer (meson -Dvirgl_gl=true -Dvkr_source=<virglrenderer with the patches> -Dc_link_args=-rdynamic, so
that the wait hooks are in the dynamic symbol table), running vrend on Zink over lavapipe.  The clients are tests/vrend-wait/client.c on Mesa's virgl driver with the vtest
winsys in gpud's dialect (deps/mesa/conformance-patches/0001 and 0002, built to --virgl-sysroot; 0002 gives each client its own range of the shared resource ids).  tests/vrend-wait/layer.c is a Vulkan layer loaded into gpud-host that pauses the
first vkAllocateMemory (of --min-bytes or more) made from inside a GL call on a thread that holds the renderer lock, after the others are drawing, the way RADV's balloon wait does, through gpud's exported
ps5wl_gpud_renderer_wait_begin/_end.

  release   the hooks are used (Mesa 0136 / vrend 0172): while the pause lasts the other clients must go on drawing;
  control   the pause sleeps with the lock held (the behaviour before): the other clients must stand still for it (this proves the pause is inside the lock).
Either way every client's pixels must be right, the pause must be the whole length asked, and gpud's log must hold no renderer error.  --tsan (gpud-host built with
-Db_sanitize=thread; run it under `setarch x86_64 -R`): the run is made twice without a pause first; the ThreadSanitizer reports of the run with the pause that are not among
those of the runs without it, or that name the wait hooks, fail the test (Mesa's and lavapipe's own reports are the baseline).
Exit status 0: all of that held."""
import argparse, os, re, shutil, signal, subprocess, sys, tempfile, time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ERRORS = re.compile(r'illegal|virgl_error|GL error|context lost|ctx lost|failed to|AddressSanitizer|runtime error|Assertion|FATAL|SIGSEGV', re.I)
OURS = re.compile(r'renderer_wait|virgl_renderer_wait|vrend_native_begin|vrend_native_end|virgl_blocking_(?:release|reacquire)|gpud_fair_|gpud_renderer_wait')
BENIGN = re.compile(r'failed to (?:get|read|open)\b.*(?:drm|render node|dri)|Failed to open|VK_ERROR_INCOMPATIBLE_DRIVER', re.I)


def build(out):
    layer = out / 'libps5wl_test_wait_layer.so'
    client = out / 'client'
    subprocess.run(['gcc', '-shared', '-fPIC', '-O1', '-Wall', '-Wextra', '-Werror', '-o', layer, HERE / 'layer.c', '-ldl'], check=True)
    subprocess.run(['gcc', '-O1', '-Wall', '-Wextra', '-Werror', '-o', client, HERE / 'client.c', '-lEGL', '-lGLESv2'], check=True)
    (out / 'VK_LAYER_ps5wl_test_wait.json').write_text((HERE / 'layer.json.in').read_text().replace('@LIB@', str(layer)))
    return client


def frames_in(path, t0, t1):
    n = 0
    for line in Path(path).read_text().split():
        if t0 <= int(line) <= t1:
            n += 1
    return n


def parse():
    ap = argparse.ArgumentParser()
    ap.add_argument('--gpud', required=True)
    ap.add_argument('--virgl-sysroot', required=True)
    ap.add_argument('--mode', choices=['release', 'control'], default='release')
    ap.add_argument('--seconds', type=float, default=6)
    ap.add_argument('--pause-ms', type=int, default=1500)
    ap.add_argument('--clients', type=int, default=2, help='the clients that only draw (B, C, ...)')
    ap.add_argument('--min-bytes', type=int, default=262144, help='the layer pauses the first allocation of at least this size made by a thread holding the renderer lock, after the arm')
    ap.add_argument('--out')
    ap.add_argument('--icd', default='/usr/share/vulkan/icd.d/lvp_icd.json')
    ap.add_argument('--extra-ld', default='', help='more LD_LIBRARY_PATH entries (libepoxy)')
    ap.add_argument('--tsan', action='store_true')
    return ap.parse_args()


def run_once(a, out, pauses):
    out.mkdir(parents=True, exist_ok=True)
    client = build(out)
    sock, rd, log, arm = out / 'vt', out / 'rd', out / 'wait.log', out / 'arm'
    for p in (sock, rd, log, arm):
        p.unlink(missing_ok=True)
    srv_env = dict(os.environ, PS5WL_GPUD_TEST_VIRGL='1', EGL_PLATFORM='surfaceless', MESA_LOADER_DRIVER_OVERRIDE='zink', LIBGL_ALWAYS_SOFTWARE='1',
                   VK_ICD_FILENAMES=a.icd, VK_LAYER_PATH=str(out), VK_INSTANCE_LAYERS='VK_LAYER_ps5wl_test_wait', PS5WL_TEST_WAIT_MS=str(a.pause_ms), PS5WL_TEST_WAIT_COUNT=str(pauses),
                   PS5WL_TEST_WAIT_LOG=str(log), PS5WL_TEST_WAIT_ARM=str(arm), PS5WL_TEST_WAIT_MIN_BYTES=str(a.min_bytes), PS5WL_TEST_WAIT_NO_RELEASE='1' if a.mode == 'control' else '0', TSAN_OPTIONS=os.environ.get('TSAN_OPTIONS', 'halt_on_error=0 history_size=4'))
    if a.extra_ld:
        srv_env['LD_LIBRARY_PATH'] = a.extra_ld + ':' + srv_env.get('LD_LIBRARY_PATH', '')
    server_log = open(out / 'server.log', 'w')
    server = subprocess.Popen([a.gpud, str(sock), str(rd)], env=srv_env, stdout=server_log, stderr=subprocess.STDOUT, start_new_session=True)
    try:
        for _ in range(100):
            if sock.exists():
                break
            time.sleep(0.2)
        else:
            sys.exit('gpud-host did not come up')
        cl_env = dict(os.environ, EGL_PLATFORM='surfaceless', LIBGL_ALWAYS_SOFTWARE='1', GALLIUM_DRIVER='virpipe', VTEST_GPUD_DIALECT='1', VTEST_SOCKET_NAME=str(sock),
                      LD_LIBRARY_PATH=a.virgl_sysroot + ':' + a.extra_ld)
        procs = []
        names = ['A'] + [chr(ord('B') + i) for i in range(a.clients)]

        def start(name, i, seconds, extra):
            args = [str(client), name, str(seconds), str(out / f'{name}.frames')] + extra
            procs.append((name, subprocess.Popen(args, env=dict(cl_env, VTEST_RES_ID_BASE=str(1 + 100000 * i)), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)))

        # B, C ... first: they are drawing steadily when the pause comes.  Then the layer is armed and A starts: its first allocations (a new context's, made from inside GL calls
        # on the thread that holds the renderer lock) are what is paused.
        for i, name in enumerate(names[1:], 1):
            start(name, i, a.seconds + 2.5, [])
            time.sleep(0.3)
        time.sleep(1.5)
        arm.write_text('armed')
        start('A', 0, a.seconds, ['600', '1024'])
        results, failed = {}, False
        for name, p in procs:
            try:
                text = p.communicate(timeout=a.seconds + 60)[0]
            except subprocess.TimeoutExpired:
                p.kill()
                text = p.communicate()[0] + '\n(the client did not finish: a hang)'
            m = re.search(r'RESULT .*', text)
            results[name] = m.group(0) if m else 'NO RESULT: ' + text[-300:]
            print(results[name])
            if p.returncode != 0 or not m or not re.search(r'mismatches=0 ', results[name]):
                failed = True
    finally:
        os.killpg(server.pid, signal.SIGTERM)
        try:
            server.wait(timeout=20)
        except subprocess.TimeoutExpired:
            os.killpg(server.pid, signal.SIGKILL)
        server_log.close()

    # the pauses
    server_text = (out / 'server.log').read_text(errors='replace')
    tsan = tsan_reports(server_text)
    spans = [tuple(map(int, line.split())) for line in log.read_text().splitlines()] if log.exists() else []
    print(f'pauses: {len(spans)} (asked for {pauses})')
    ok = True
    if pauses and not spans:
        print('FAIL: no allocation was paused (the layer saw no vkAllocateMemory of the minimum size from a thread that holds the renderer lock and may let it go)')
        ok = False
    for t0, t1, released, size in spans:
        length = (t1 - t0) / 1e6
        counts = {n: frames_in(out / f'{n}.frames', t0, t1) for n in names[1:]}
        print(f'  pause {size >> 20} MiB: {length:.0f} ms, released={released}, frames of the other clients inside it: {counts}')
        if length < a.pause_ms - 50:
            print('  FAIL: the pause was cut short'); ok = False
        if a.mode == 'release':
            if not released:
                print('  FAIL: the release was refused here (ctx0 or an unarmed path): no test of the release'); ok = False
            elif any(c < 10 for c in counts.values()):
                print('  FAIL: the other clients did not go on drawing during the pause'); ok = False
        else:
            if any(c > 3 for c in counts.values()):
                print('  FAIL: control run: the other clients drew during a pause that holds the lock (the pause is not inside the lock)'); ok = False
    bad = [l for l in server_text.splitlines() if ERRORS.search(l) and not BENIGN.search(l)]
    for l in bad[:20]:
        print('  server:', l[:200])
    if bad:
        ok = False
    for l in server_text.splitlines():
        if 'renderer-wait' in l or 'vrend-wait-layer' in l:
            print('  server:', l[:200])
    return ok and not failed, tsan


def tsan_signatures(report):
    """What a ThreadSanitizer report is about, without addresses, thread ids and pids: its kind and the frames, by function or library offset."""
    frames = re.findall(r'#\d+ (\S+) (\S+)', report)
    return (re.search(r'WARNING: ThreadSanitizer: (.*?) \(', report) or re.search(r'WARNING: ThreadSanitizer: (.*)', report)).group(1) + ' | ' + ' > '.join(
        f if not f.startswith('0x') else loc.split('+')[-1] for f, loc in frames[:3])


def tsan_reports(text):
    out = []
    for block in re.split(r'(?=WARNING: ThreadSanitizer)', text)[1:]:
        block = block.split('SUMMARY: ThreadSanitizer')[0]
        out.append(block)
    return out


def main():
    a = parse()
    out = Path(a.out) if a.out else Path(tempfile.mkdtemp(prefix='vrend-wait-'))
    if not a.tsan:
        ok, _ = run_once(a, out, 1)
        print('PASS' if ok else 'FAIL', f'(mode {a.mode}, out {out})')
        sys.exit(0 if ok else 1)
    # under ThreadSanitizer: two runs without a pause give the reports Mesa, lavapipe and vrend's start-up already have; the run with the pause must add none and name none of the hooks
    base = set()
    for i in (1, 2):
        print(f'-- baseline {i}: no pause')
        ok, reports = run_once(a, out / f'base{i}', 0)
        base |= {tsan_signatures(r) for r in reports}
        if not ok:
            sys.exit('FAIL: the baseline run (no pause) failed')
    print(f'baseline: {len(base)} distinct reports')
    print('-- the run with the pause')
    ok, reports = run_once(a, out / 'pause', 1)
    new, ours = [], []
    for r in reports:
        if OURS.search(r):
            ours.append(r)
        sig = tsan_signatures(r)
        if sig not in base:
            new.append(sig)
    print(f'ThreadSanitizer: {len(reports)} reports in the run with the pause, {len(set(new))} not in the baseline, {len(ours)} naming the wait hooks or the renderer lock')
    for sig in sorted(set(new))[:10]:
        print('  new:', sig[:200])
    ok = ok and not new and not ours
    print('PASS' if ok else 'FAIL', f'(mode {a.mode}, tsan, out {out})')
    sys.exit(0 if ok else 1)


main()
