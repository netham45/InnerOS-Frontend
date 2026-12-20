#!/usr/bin/env python3
"""Host test of asynchronous GL shader compiles and links in vrend (gpu-server patch 0177): a compile and a link that take seconds stall neither the other clients nor the client's own
draws with other programs; only the draw that uses the program waits for it, and what everyone drew is right.

  run.py --gpud PATH_TO_gpud-host --virgl-sysroot DIR --out DIR [--link-ms 2000] [--compile-ms 600] [--use-after-ms 3500] [--clients 2] [--seconds 7] [--max-gap-ms 300]
         [--abandon] [--expect pass|fail]

gpud-host is the host build of the real gpud with the in-process virgl renderer (meson -Dvirgl_gl=true -Dvkr_source=<virglrenderer with the patches>), vrend on Zink over lavapipe.
The clients are tests/vrend-async/client.c on Mesa's virgl driver with the vtest winsys in gpud's dialect (deps/mesa/conformance-patches 0001 and 0002).  link_delay.c is
preloaded into gpud-host: the glCompileShader of a shader and the glLinkProgram of a program that hold the number 7654321 (client A's second program) sleep --compile-ms and
--link-ms first, on whatever thread vrend makes the call on.

Client A starts after B, C (which only draw) are running; 1 s later A calls glLinkProgram on P2 (the guest sends VIRGL_CCMD_LINK_SHADER) and goes on drawing with P1;
--use-after-ms after that it switches to P2.  --use-after-ms 0: A draws with P2 at once (its draw waits for the program, nothing else does).  --abandon: A exits 0.6 s into its
link, the context goes while the jobs are in flight.

  1. the slow compile and the slow link happened (the preload's log), as long as asked, and the first link started at A's glLinkProgram
  2. B and C: no gap between frames longer than --max-gap-ms during the compile and during the link, and each drew at least 20 frames inside them
  3. A (with --use-after-ms past the link): at least 20 frames with P1 between its glLinkProgram and the end of the link (its own draws are not held up)
  4. A: its first frame with P2 was read back after the end of the link (the draw waited for the program), and every pixel of every client and frame is right (P2's too)
  5. gpud is still up, and its log holds no renderer error
Prints RESULT PASS or FAIL; exit status 0 when --expect holds (--expect fail: the mutant check: the run must fail)."""
import argparse, os, re, signal, subprocess, sys, time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ERRORS = re.compile(r'illegal|virgl_error|GL error|context lost|ctx lost|Error linking|Shader failed|AddressSanitizer|runtime error|Assertion|FATAL|SIGSEGV', re.I)
BENIGN = re.compile(r'failed to (?:get|read|open)\b.*(?:drm|render node|dri)|Failed to open|VK_ERROR_INCOMPATIBLE_DRIVER', re.I)


def build(out, separable=False):
    shim = out / 'link_delay.so'
    client = out / 'client'
    subprocess.run(['gcc', '-shared', '-fPIC', '-O1', '-Wall', '-Wextra', '-Werror', '-o', shim, HERE / 'link_delay.c', '-ldl', '-lpthread', '-lEGL'], check=True)
    if separable:
        subprocess.run(['gcc', '-O1', '-Wall', '-Wextra', '-Werror', '-o', client, HERE / 'separable.c', '-lEGL', '-lGL'], check=True)
    else:
        subprocess.run(['gcc', '-O1', '-Wall', '-Wextra', '-Werror', '-o', client, HERE / 'client.c', '-lEGL', '-lGLESv2'], check=True)
    return shim, client


def events(path):
    ev = {'F': [], 'L': [], 'U': []}
    for line in Path(path).read_text().splitlines():
        parts = line.split()
        if len(parts) == 2 and parts[0] in ev and parts[1].isdigit():   # a client that died leaves a half line
            ev[parts[0]].append(int(parts[1]))
    return ev


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--gpud', required=True)
    ap.add_argument('--virgl-sysroot', required=True)
    ap.add_argument('--link-ms', type=int, default=2000)
    ap.add_argument('--compile-ms', type=int, default=600)
    ap.add_argument('--use-after-ms', type=int, default=3500)
    ap.add_argument('--clients', type=int, default=2)
    ap.add_argument('--seconds', type=float, default=7)
    ap.add_argument('--max-gap-ms', type=float, default=300)
    ap.add_argument('--icd', default='/usr/share/vulkan/icd.d/lvp_icd.json')
    ap.add_argument('--extra-ld', default='')
    ap.add_argument('--expect', choices=['pass', 'fail'], default='pass')
    ap.add_argument('--abandon', action='store_true', help='A exits 0.6 s into its link: the context goes while its link is still running; the others must not notice and gpud must stay up')
    ap.add_argument('--separable', action='store_true', help='the clients are separable.c (desktop GL core, separable programs in program pipelines) instead of client.c (GLES2)')
    ap.add_argument('--link-on-pbuffer', action='store_true', help='client.c links its first program with a pbuffer\'s framebuffer bound and draws into an FBO afterwards: the link-time state is not the draw\'s')
    ap.add_argument('--scan-ms', type=int, default=0, help='the program binaries\' directory has 80 files and every lstat / unlink of them takes this long: the walk of the directory is slow')
    ap.add_argument('--max-start-ms', type=int, default=1500, help='with --scan-ms: the longest a client may take to its first frame')
    ap.add_argument('--out', required=True)
    a = ap.parse_args()
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    shim, client = build(out, a.separable)
    sock, rd, delay_log = out / 'vt', out / 'rd', out / 'link.log'
    for p in (sock, rd, delay_log):
        p.unlink(missing_ok=True)
    srv_env = dict(os.environ, PS5WL_GPUD_TEST_VIRGL='1', EGL_PLATFORM='surfaceless', MESA_LOADER_DRIVER_OVERRIDE='zink', LIBGL_ALWAYS_SOFTWARE='1', VK_ICD_FILENAMES=a.icd,
                   LD_PRELOAD=str(shim), PS5WL_TEST_LINK_MS=str(a.link_ms), PS5WL_TEST_COMPILE_MS=str(a.compile_ms), PS5WL_TEST_LINK_LOG=str(delay_log),
                   XDG_CACHE_HOME=str(out / 'xdg'),   # the program binary cache's directory (built with it): hook-time links are saved by the worker
                   mesa_glthread='false')   # what the compositor sets: the owner's GL calls take effect when made, so a worker sees them (a glthread would queue them)
    if a.extra_ld:
        srv_env['LD_LIBRARY_PATH'] = a.extra_ld + ':' + srv_env.get('LD_LIBRARY_PATH', '')
    if a.scan_ms:
        d = out / 'xdg' / 'vrend-programs'
        d.mkdir(parents=True, exist_ok=True)
        d.chmod(0o700)
        for i in range(40):
            (d / f'{i:03x}.bin').write_bytes(b'x' * 64)          # the first layout's slots
            (d / f'{i:02x}').mkdir(exist_ok=True)
            (d / f'{i:02x}' / f'{i:032x}.bin').write_bytes(b'x' * 64)   # a file of the new layout that no program asks for
        srv_env['PS5WL_TEST_SCAN_MS'] = str(a.scan_ms)
    server_log = open(out / 'server.log', 'w')
    server = subprocess.Popen([a.gpud, str(sock), str(rd)], env=srv_env, stdout=server_log, stderr=subprocess.STDOUT, start_new_session=True)
    results, failed = {}, False
    try:
        for _ in range(100):
            if sock.exists():
                break
            time.sleep(0.2)
        else:
            sys.exit('gpud-host did not come up')
        # the guest's own shader cache would answer a repeated glLinkProgram without a LINK_SHADER reaching the host
        cl_env = dict(os.environ, EGL_PLATFORM='surfaceless', LIBGL_ALWAYS_SOFTWARE='1', GALLIUM_DRIVER='virpipe', VTEST_GPUD_DIALECT='1', VTEST_SOCKET_NAME=str(sock),
                      MESA_SHADER_CACHE_DISABLE='true', LD_LIBRARY_PATH=a.virgl_sysroot + ':' + a.extra_ld)
        if a.link_on_pbuffer:
            cl_env['VREND_CLIENT_LINK_ON_PBUFFER'] = '1'
        procs = []
        names = ['A'] + [chr(ord('B') + i) for i in range(a.clients)]

        started = {}

        def start(name, i, seconds, extra):
            started[name] = time.monotonic_ns()
            args = [str(client), name, str(seconds), str(out / f'{name}.events')] + extra
            procs.append((name, subprocess.Popen(args, env=dict(cl_env, VTEST_RES_ID_BASE=str(1 + 100000 * i)), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)))

        for i, name in enumerate(names[1:], 1):
            start(name, i, a.seconds + 2.5, [])
            time.sleep(0.3)
        time.sleep(1.5)
        start('A', 0, 1.6 if a.abandon else a.seconds, ['1000', str(a.use_after_ms)])
        for name, p in procs:
            try:
                text = p.communicate(timeout=a.seconds + 60)[0]
            except subprocess.TimeoutExpired:
                p.kill()
                text = p.communicate()[0] + '\n(the client did not finish: a hang)'
            m = re.search(r'RESULT .*', text)
            results[name] = m.group(0) if m else 'NO RESULT: ' + text[-300:]
            print(results[name])
            for line in text.splitlines():
                if ': frame ' in line:
                    print('    ' + line)
            if p.returncode != 0 or not m or not re.search(r'mismatches=0 ', results[name]):
                failed = True
    finally:
        server_alive = server.poll() is None
        try:
            os.killpg(server.pid, signal.SIGTERM)
            server.wait(timeout=20)
        except ProcessLookupError:
            pass
        except subprocess.TimeoutExpired:
            os.killpg(server.pid, signal.SIGKILL)
        server_log.close()

    ok = not failed
    if failed:
        print('FAIL: a client drew wrong pixels, hung or died')
    # the preload's log: "B t tid" / "E t tid" when a slow link starts / ends, "CB" / "CE" the same for a compile.  A call on another thread is another span.
    spans, cspans, begun = [], [], {}
    if delay_log.exists():
        for line in delay_log.read_text().splitlines():
            k, t, tid = line.split()
            if k in ('B', 'CB'):
                begun[(k, tid)] = int(t)
            else:
                start = begun.pop(('B' if k == 'E' else 'CB', tid), None)
                if start is not None:
                    (spans if k == 'E' else cspans).append((start, int(t)))
    spans.sort()
    cspans.sort()
    ev = events(out / 'A.events')
    if not spans:
        print('FAIL: the delayed link never happened')
        ok = False
    elif not ev['L'] or (not ev['U'] and not a.abandon):
        print('FAIL: A did not link and use P2 (L=%s U=%s)' % (ev['L'], ev['U']))
        ok = False
    else:
        l, u = ev['L'][0], (ev['U'][0] if ev['U'] else None)
        for label, group, asked in (('compile', cspans, a.compile_ms), ('link', spans, a.link_ms)):
            for n, (b, e) in enumerate(group):
                print('%s %d: %.0f ms, %+.0f ms from A\'s glLinkProgram' % (label, n + 1, (e - b) / 1e6, (b - l) / 1e6))
                if (e - b) / 1e6 < asked - 50:
                    print('  FAIL: the %s was shorter than asked' % label); ok = False
                for name in names[1:]:
                    fr = events(out / f'{name}.events')['F']
                    inside = [t for t in fr if b <= t <= e]
                    gaps = [(y - x) / 1e6 for x, y in zip([b] + inside, inside + [e])]
                    print(f'  {name}: {len(inside)} frames inside the {label}, longest gap {max(gaps):.0f} ms')
                    if len(inside) < 20 or max(gaps) > a.max_gap_ms:
                        print(f'  FAIL: {name} was held up by the {label}'); ok = False
        b, e = spans[0]
        if (b - l) / 1e6 > a.compile_ms + 800:
            print('  FAIL: the first link did not start at A\'s glLinkProgram (the guest sent no LINK_SHADER: its own shader cache answered?)'); ok = False
        b = min([b] + [cb for cb, ce in cspans if cb < e])   # A's window: from the start of its compile to the end of its link
        if u is not None:
            own = [t for t in ev['F'] if b <= t <= e and t < u]
            print(f'  A: {len(own)} frames with P1 inside the first link; first P2 frame {(u - spans[-1][1]) / 1e6:+.0f} ms from the end of the last link')
            if a.use_after_ms >= a.link_ms + 500 and len(own) < 20:
                print('  FAIL: A\'s own draws with P1 were held up by its link'); ok = False
            if u < spans[-1][1]:
                print('  FAIL: A drew with P2 before the link had finished'); ok = False
    if not server_alive:
        print('FAIL: gpud-host died'); ok = False
    server_text = (out / 'server.log').read_text(errors='replace')
    bad = [l for l in server_text.splitlines() if ERRORS.search(l) and not BENIGN.search(l)]
    for l in bad[:20]:
        print('  server:', l[:200])
    if bad:
        ok = False
    if a.scan_ms:
        # the program binaries' directory holds files of the first layout and others, and every lstat / unlink of it is slow (the shim): its walk takes seconds.  Nobody's first frame may wait for it
        # (the walk was under the lock of vrend_binary_init, which every draw's program creation takes, and in the job that saved the first program).
        walks = [int(x) for x in re.findall(r'binary directory ms=(\d+)', server_text)]
        print('directory walk: %s ms' % (walks or 'none finished'))
        if not walks or max(walks) < 3000:
            print('  FAIL: the directory walk was not slow (the test did not exercise it)'); ok = False
        for name in names:
            frames = events(out / f'{name}.events')['F']
            first = (frames[0] - started[name]) / 1e6 if frames else float('inf')
            print(f'  {name}: first frame {first:.0f} ms after its start')
            if first > a.max_start_ms:
                print(f'  FAIL: {name} waited for the directory walk'); ok = False
    # the totals line gpud writes when it stops.  Every program of client.c is made by the guest's glLinkProgram and used by a draw, none is made by a draw: the shader variant the link
    # made is the variant the draw selects (a link ahead of the draw that the draw does not use is a link the draw waits for all over again).  The separable clients' programs are
    # pipelines the draw assembles from stages that were linked ahead: made by a draw by definition.
    programs = re.findall(r'programs hook=(\d+) draw=(\d+) hook_used=(\d+)', server_text)
    if programs and server_alive:
        hook, draw, used = map(int, programs[-1])
        print(f'programs: {hook} made by the guest\'s link, {draw} by a draw, {used} of the first kind used by a draw')
        if draw != 0 and not a.separable:
            print('  FAIL: a draw had to make a program (the guest\'s link did not make the variant the draw needed)'); ok = False
    print('RESULT', 'PASS' if ok else 'FAIL')
    sys.exit(0 if ok == (a.expect == 'pass') else 1)


main()
