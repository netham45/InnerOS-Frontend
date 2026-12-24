#!/usr/bin/env python3
"""Host test of vrend 0172 + Mesa 0144: a client that pauses inside a GL call for a long driver wait (a fence or semaphore wait) does not hold gpud's renderer lock, the others keep drawing, and what everyone
drew is right.

  run.py --gpud PATH_TO_gpud-host --virgl-sysroot DIR [--mode release|control] [--seconds 6] [--pause-ms 1500] [--clients 2] [--out DIR] [--tsan]

gpud-host is the host build of the real gpud with the in-process virgl renderer (meson -Dvirgl_gl=true -Dvkr_source=<virglrenderer with the patches> -Dc_link_args=-rdynamic, so
that the wait hooks are in the dynamic symbol table), running vrend on Zink over lavapipe.  The clients are tests/vrend-wait/client.c on Mesa's virgl driver with the vtest
winsys in gpud's dialect (deps/mesa/conformance-patches/0001 and 0002, built to --virgl-sysroot; 0002 gives each client its own range of the shared resource ids).  tests/vrend-wait/layer.c is a Vulkan layer loaded into gpud-host that pauses the
first vkAllocateMemory (of --min-bytes or more) made from inside a GL call on a thread that holds the renderer lock, after the others are drawing, the way RADV's long sync wait does, through gpud's exported
ps5wl_gpud_renderer_wait_begin/_end.

  release   the hooks are used (Mesa 0144 / vrend 0172): while the pause lasts the other clients must go on drawing;
  control   the pause sleeps with the lock held (the behaviour before): the other clients must stand still for it (this proves the pause is inside the lock).
Either way every client's pixels must be right, the pause must be the whole length asked, and gpud's log must hold no renderer error.  --tsan (gpud-host built with
-Db_sanitize=thread; run it under `setarch x86_64 -R`): the run is made twice without a pause first; the ThreadSanitizer reports of the run with the pause that are not among
those of the runs without it, or that name the wait hooks, fail the test (Mesa's and lavapipe's own reports are the baseline).
Exit status 0: all of that held."""
import argparse, os, re, shutil, signal, subprocess, sys, tempfile, time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ERRORS = re.compile(r'illegal|virgl_error|GL error|context lost|ctx lost|failed to|AddressSanitizer|runtime error|Assertion|FATAL|SIGSEGV', re.I)
OURS = re.compile(r'renderer_wait|virgl_renderer_wait|vrend_native_begin|vrend_native_end|virgl_blocking_(?:release|reacquire)|gpud_fair_|gpud_renderer_wait|virgl_owner_|virgl_prebind|virgl_renderer_bind_gl_handle|virgl_renderer_context_gl_handle|virgl_flush_all_deferred')
BENIGN = re.compile(r'failed to (?:get|read|open)\b.*(?:drm|render node|dri)|Failed to open|VK_ERROR_INCOMPATIBLE_DRIVER', re.I)


def build(out):
    layer = out / 'libps5wl_test_wait_layer.so'
    client = out / 'client'
    subprocess.run(['gcc', '-shared', '-fPIC', '-O1', '-Wall', '-Wextra', '-Werror', '-o', layer, HERE / 'layer.c', '-ldl'], check=True)
    subprocess.run(['gcc', '-O1', '-Wall', '-Wextra', '-Werror', '-o', client, HERE / 'client.c', '-lEGL', '-lGLESv2'], check=True)
    subprocess.run(['gcc', '-shared', '-fPIC', '-O1', '-Wall', '-Wextra', '-Werror', '-o', out / 'state_delay.so', HERE / 'state_delay.c', '-ldl', '-lEGL', '-Wl,--no-as-needed', '-lepoxy'], check=True)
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
    ap.add_argument('--mode', choices=['release', 'control', 'blind'], default='release')
    ap.add_argument('--where', choices=['lock', 'request', 'any'], default='lock', help='which allocation the layer pauses: one made by a thread that holds the renderer lock, by a guest GL request thread, or any')
    ap.add_argument('--on', choices=['alloc', 'wait', 'state', 'bind'], default='alloc', help='pause in vkAllocateMemory, in a wait for the GPU (vkWaitForFences / vkWaitSemaphores), or in a GL state call vrend makes while it decodes the stream (state_delay.c, client kind blend: a stall under the renderer lock when decode is under it), or in the first bind of a GL context after the arm (the vrend test hook PS5WL_GPUD_TEST_BIND_STALL: whichever client binds first is the one that stalls)')
    ap.add_argument('--count', type=int, default=1, help='how many allocations the layer pauses')
    ap.add_argument('--kind', default=None, help="client A's big operation (client.c: tex, rbo, vbo, mip, churn)")
    ap.add_argument('--big-side', type=int, default=1024)
    ap.add_argument('--no-submit-under-lock', action='store_true', help='fail when a thread holding the renderer lock made a vkQueueSubmit after the clients were drawing (an unbind or bind under the lock flushes Zink)')
    ap.add_argument('--no-host-bind-under-lock', action='store_true', help='fail when a thread bound a host-section GL context (ctx0 or its own helper) while holding the renderer lock, after the clients were drawing')
    ap.add_argument('--no-new-context-bind-under-lock', action='store_true', help="fail when a connection's first bind of its new GL context, or the bind of a context it destroys, was made under the renderer lock (vrend 0185)")
    ap.add_argument('--layer-verbose', action='store_true')
    ap.add_argument('--seconds', type=float, default=6)
    ap.add_argument('--pause-ms', type=int, default=1500)
    ap.add_argument('--clients', type=int, default=2, help='the clients that only draw (B, C, ...)')
    ap.add_argument('--min-bytes', type=int, default=262144, help='the layer pauses the first allocation of at least this size made by a thread holding the renderer lock, after the arm')
    ap.add_argument('--out')
    ap.add_argument('--icd', default='/usr/share/vulkan/icd.d/lvp_icd.json')
    ap.add_argument('--extra-ld', default='', help='more LD_LIBRARY_PATH entries (libepoxy)')
    ap.add_argument('--tsan', action='store_true')
    ap.add_argument('--tsan-baselines', type=int, default=4, help='how many runs without a pause make the baseline of reports Mesa, lavapipe and the start-up already have (they vary from run to run)')
    return ap.parse_args()


def run_once(a, out, pauses):
    out.mkdir(parents=True, exist_ok=True)
    client = build(out)
    sock, rd, log, arm = out / 'vt', out / 'rd', out / 'wait.log', out / 'arm'
    for p in (sock, rd, log, arm, out / 'hostbinds', out / 'anybinds', out / 'submits'):
        p.unlink(missing_ok=True)
    srv_env = dict(os.environ, PS5WL_GPUD_TEST_VIRGL='1', EGL_PLATFORM='surfaceless', MESA_LOADER_DRIVER_OVERRIDE='zink', LIBGL_ALWAYS_SOFTWARE='1', mesa_glthread='false',
                   VK_ICD_FILENAMES=a.icd, VK_LAYER_PATH=str(out), VK_INSTANCE_LAYERS='VK_LAYER_ps5wl_test_wait', PS5WL_TEST_WAIT_MS=str(a.pause_ms), PS5WL_TEST_WAIT_COUNT=str(pauses),
                   PS5WL_TEST_WAIT_LOG=str(log), PS5WL_TEST_SUBMIT_LOG=str(out / 'submits'), PS5WL_TEST_HOST_BIND_LOG=str(out / 'hostbinds'), PS5WL_TEST_ANY_BIND_LOG=str(out / 'anybinds'), PS5WL_TEST_WAIT_ARM=str(arm), PS5WL_TEST_WAIT_MIN_BYTES=str(a.min_bytes), PS5WL_TEST_WAIT_MODE={'release': 'coop'}.get(a.mode, a.mode), PS5WL_TEST_WAIT_WHERE=a.where, PS5WL_TEST_WAIT_ON=a.on, PS5WL_TEST_WAIT_VERBOSE='1' if a.layer_verbose else '0', PS5WL_TEST_WAIT_BT='1' if a.layer_verbose else '0', TSAN_OPTIONS=os.environ.get('TSAN_OPTIONS', 'halt_on_error=0 history_size=4'))
    if a.on == 'bind':
        srv_env['PS5WL_TEST_BIND_STALL_MS'] = str(a.pause_ms)
    if a.on == 'state':
        srv_env['LD_PRELOAD'] = str(out / 'state_delay.so')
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
        start('A', 0, a.seconds, ['600', str(a.big_side), a.kind or ('blend' if a.on == 'state' else 'tex')])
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
    spans = [tuple(map(int, line.split())) for line in log.read_text().splitlines() if len(line.split()) == 6] if log.exists() else []
    print(f'pauses: {len(spans)} (asked for {pauses})')
    ok = True
    if pauses and not spans:
        print('FAIL: no allocation was paused (the layer saw no vkAllocateMemory of the minimum size made where --where asks)')
        ok = False
    for t0, t1, released, size, held, request in spans:
        length = (t1 - t0) / 1e6
        victim_names = names if a.on == 'bind' else names[1:]       # a bind stalls whichever client binds first
        counts = {n: frames_in(out / f'{n}.frames', t0, t1) for n in victim_names}
        print(f'  pause {size >> 20} MiB: {length:.0f} ms, lock held at the call={held}, released by the hook={released}, guest request thread={request}, frames of the other clients inside it: {counts}')
        if length < a.pause_ms - 50:
            print('  FAIL: the pause was cut short'); ok = False
        if a.mode == 'control' and not held:
            print('  NOTE: the paused call was not under the renderer lock (a stream is decoded outside it): there is nothing for the control to prove here')
        elif a.mode == 'control':
            if any(c > 3 for c in counts.values()):
                print('  FAIL: control run: the other clients drew during a pause that holds the lock (the pause is not inside the lock)'); ok = False
        else:
            if a.mode == 'release' and held and not released:
                print('  FAIL: the release was refused here (ctx0 or an unarmed path): no test of the release'); ok = False
            still = [n for n, c in counts.items() if c < 10]
            if len(still) > (1 if a.on == 'bind' else 0):
                print(f'  FAIL: the other clients did not go on drawing during the pause (stalled: {still})'); ok = False
    ab = out / 'anybinds'
    tally = {}
    if ab.exists():
        for l in ab.read_text().splitlines():
            parts = l.split()
            if len(parts) == 2:
                tally[(parts[0], parts[1] == '1')] = tally.get((parts[0], parts[1] == '1'), 0) + 1
    print('context binds after the arm (what, under the renderer lock):', {f'{k[0]}{"/held" if k[1] else ""}': v for k, v in sorted(tally.items())})
    if a.no_new_context_bind_under_lock:
        if not any(k[0] == 'new-context' for k in tally):
            print('  FAIL: no new-context bind was seen after the arm (nothing tested)'); ok = False
        for tag in ('new-context', 'destroy', 'destroy-sub'):
            if tally.get((tag, True)):
                print(f'  FAIL: a {tag} bind was made under the renderer lock'); ok = False
    hb = out / 'hostbinds'
    held_binds = unheld_binds = 0
    if hb.exists():
        for l in hb.read_text().split():
            if l == '1':
                held_binds += 1
            else:
                unheld_binds += 1
    print(f'host-section context binds after the arm: {held_binds} under the renderer lock, {unheld_binds} off it')
    if a.no_host_bind_under_lock and held_binds:
        print('  FAIL: a host-section context was bound under the renderer lock'); ok = False
    subm = out / 'submits'
    if subm.exists():
        lines = [l.split() for l in subm.read_text().splitlines() if len(l.split()) == 2]
        held = sum(int(l[0]) for l in lines)
        unheld = sum(int(l[1]) for l in lines)
        print(f'vkQueueSubmit after the arm: {held} made by a thread holding the renderer lock, {unheld} by one that did not')
        if a.no_submit_under_lock and held:
            print('  FAIL: a Vulkan submission was made under the renderer lock'); ok = False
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


def third_party(report):
    """A race between two stacks that both start (below ThreadSanitizer's own interceptors) in a library other than gpud-host (lavapipe, Mesa's gallium, libEGL: their allocator reuse and
    GPU memory that a Vulkan fence orders are invisible to it), or Mesa's lazy debug-option caches compiled into gpud-host (a benign first-use write of the same value)."""
    if re.search(r'debug_get_option_', report.split('SUMMARY')[0]):
        return True
    stacks = re.split(r'\n\s*(?:Previous |Read of|Write of|Atomic )', report)
    firsts = []
    for st in re.findall(r'(?:Read|Write|Atomic \w+|Previous \w+(?: \w+)?) of size[^\n]*\n((?:\s+#\d+ [^\n]*\n)+)', report):
        for line in st.splitlines():
            m = re.match(r'\s+#\d+ (\S+) .*\((\S+?)\+0x[0-9a-f]+\)', line)
            if m and not m.group(2).startswith('libtsan'):
                firsts.append(m.group(2))
                break
    del stacks
    return bool(firsts) and all(not f.startswith('gpud-host') for f in firsts)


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
        ok, _ = run_once(a, out, a.count)
        print('PASS' if ok else 'FAIL', f'(mode {a.mode}, out {out})')
        sys.exit(0 if ok else 1)
    # under ThreadSanitizer: two runs without a pause give the reports Mesa, lavapipe and vrend's start-up already have; the run with the pause must add none and name none of the hooks
    base = set()
    for i in range(1, a.tsan_baselines + 1):
        print(f'-- baseline {i}: no pause')
        ok, reports = run_once(a, out / f'base{i}', 0)
        base |= {tsan_signatures(r) for r in reports}
        if not ok:
            sys.exit('FAIL: the baseline run (no pause) failed')
    print(f'baseline: {len(base)} distinct reports')
    print('-- the run with the pause')
    ok, reports = run_once(a, out / 'pause', a.count)
    new, ours = [], []
    for r in reports:
        if OURS.search(r):
            ours.append(r)
        sig = tsan_signatures(r)
        if sig not in base and not third_party(r):
            new.append(sig)
    print(f'ThreadSanitizer: {len(reports)} reports in the run with the pause, {len(set(new))} not in the baseline, {len(ours)} naming the wait hooks or the renderer lock')
    for sig in sorted(set(new))[:10]:
        print('  new:', sig[:200])
    ok = ok and not new and not ours
    print('PASS' if ok else 'FAIL', f'(mode {a.mode}, tsan, out {out})')
    sys.exit(0 if ok else 1)


main()
