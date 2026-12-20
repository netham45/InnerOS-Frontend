#!/usr/bin/env python3
"""Host test of vrend patch 0180: an occlusion query that a game polls inside the stream no longer makes the host driver submit its batch.

  run.py --gpud PATH_TO_gpud-host --virgl-sysroot DIR --out DIR [--seconds 8] [--query-every 20] [--expect pass|fail]

The guest asks for a query's result right after END_QUERY, inside the stream (Mesa's virgl_end_query encodes GET_QUERY_RESULT).  Zink answers a poll of a query that sits in its
unsubmitted batch by submitting the batch (zink_get_query_result: unflushed -> pctx->flush) and then says "not ready": every query cost a vkQueueSubmit and a fresh command buffer in the
middle of the stream.  On the console that was ~7,700 extra submissions in a 15 s window of a Half-Life 2 load (zink_flush n=12,577 against 2,417 fences).

gpud-host is the host build of the real gpud with the in-process virgl renderer (meson -Dvirgl_gl=true -Dvkr_source=<virglrenderer with core/patches>), vrend on Zink over lavapipe,
Mesa's threaded context off as on the console (GALLIUM_THREAD=0).  tests/zink-readback/layer.c is a Vulkan layer that logs every vkQueueSubmit of gpud-host.  tests/vrend-query/client.c
draws 233 draws per flush with the state changes of a Source-engine frame, an occlusion query around every --query-every'th draw (asked for after the next flush, as a game does) and a
read-back every third flush; it ends with a proof that eight queries polled in one batch give the right answers (a draw that covers the target: 1, the same draw with an empty scissor: 0).

  1. the client exited 0: every proof query became available inside 3 s and its result is right (the deferred answers are the right ones), no GL error, at least 200 queries
  2. submissions <= flushes + reads + 40 + queries / 10: one per flush and one per read-back (the batch a read-back waits for), a little setup, and not one per query (the run without
     the patch makes ~1.1 per query: 10,008 submissions for 9,006 queries and 773 flushes)
Prints RESULT PASS or FAIL; exit status 0 when --expect holds (--expect fail: the mutant check, a gpud-host built without patch 0180 must fail)."""
import argparse, os, re, signal, subprocess, sys, time
from pathlib import Path

HERE = Path(__file__).resolve().parent
LAYER_SRC = HERE.parent / 'zink-readback' / 'layer.c'
LAYER_JSON = HERE.parent / 'zink-readback' / 'layer.json.in'
ERRORS = re.compile(r'illegal|virgl_error|context lost|ctx lost|AddressSanitizer|runtime error|Assertion|FATAL|SIGSEGV', re.I)
BENIGN = re.compile(r'failed to (?:get|read|open)\b.*(?:drm|render node|dri)|Failed to open|VK_ERROR_INCOMPATIBLE_DRIVER', re.I)


def build(out):
    layer = out / 'libps5wl_test_readback_layer.so'
    client = out / 'client'
    subprocess.run(['gcc', '-shared', '-fPIC', '-O1', '-Wall', '-Wextra', '-Werror', '-o', layer, LAYER_SRC], check=True)
    (out / 'VK_LAYER_ps5wl_test_readback.json').write_text(LAYER_JSON.read_text().replace('@LIB@', str(layer)))
    subprocess.run(['gcc', '-O1', '-Wall', '-Wextra', '-Werror', '-o', client, HERE / 'client.c', '-lEGL', '-lGLESv2'], check=True)
    return client


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--gpud', required=True)
    ap.add_argument('--virgl-sysroot', required=True)
    ap.add_argument('--seconds', type=float, default=8)
    ap.add_argument('--query-every', type=int, default=20)
    ap.add_argument('--icd', default='/usr/share/vulkan/icd.d/lvp_icd.json')
    ap.add_argument('--expect', choices=['pass', 'fail'], default='pass')
    ap.add_argument('--out', required=True)
    a = ap.parse_args()
    out = Path(a.out).resolve()
    out.mkdir(parents=True, exist_ok=True)
    client = build(out)
    sock, rd, subs = out / 'vt', out / 'rd', out / 'submissions.log'
    for p in (sock, rd, subs):
        p.unlink(missing_ok=True)
    srv_env = dict(os.environ, PS5WL_GPUD_TEST_VIRGL='1', EGL_PLATFORM='surfaceless', MESA_LOADER_DRIVER_OVERRIDE='zink', LIBGL_ALWAYS_SOFTWARE='1', VK_ICD_FILENAMES=a.icd,
                   GALLIUM_THREAD='0', mesa_glthread='false', VK_LAYER_PATH=str(out), VK_INSTANCE_LAYERS='VK_LAYER_ps5wl_test_readback', PS5WL_TEST_RB_LOG=str(subs))
    server_log = open(out / 'server.log', 'w')
    server = subprocess.Popen([a.gpud, str(sock), str(rd)], env=srv_env, stdout=server_log, stderr=subprocess.STDOUT, start_new_session=True)
    ok = True
    try:
        for _ in range(100):
            if sock.exists():
                break
            time.sleep(0.2)
        else:
            sys.exit('gpud-host did not come up')
        cl_env = dict(os.environ, EGL_PLATFORM='surfaceless', LIBGL_ALWAYS_SOFTWARE='1', GALLIUM_DRIVER='virpipe', VTEST_GPUD_DIALECT='1', VTEST_SOCKET_NAME=str(sock),
                      VTEST_RES_ID_BASE='1', LD_LIBRARY_PATH=a.virgl_sysroot)
        for k in ('PS5WL_GPUD_TEST_VIRGL', 'MESA_LOADER_DRIVER_OVERRIDE', 'VK_ICD_FILENAMES'):
            cl_env.pop(k, None)
        try:
            p = subprocess.run([str(client), 'bench', str(a.seconds), '233', '3', '0', str(a.query_every)], env=cl_env, capture_output=True, text=True, timeout=a.seconds + 90)
            text, rc = p.stdout + p.stderr, p.returncode
        except subprocess.TimeoutExpired as e:
            text, rc = (e.stdout or b'').decode() + '\n(the client did not finish: a hang)', 1
    finally:
        os.killpg(server.pid, signal.SIGTERM)
        try:
            server.wait(timeout=20)
        except subprocess.TimeoutExpired:
            os.killpg(server.pid, signal.SIGKILL)
        server_log.close()
    m = re.search(r'RESULT .*', text)
    print(m.group(0) if m else 'NO RESULT: ' + text[-300:])
    if rc != 0 or not m:
        print('FAIL 1: the client failed (a query result is wrong or never became available, or it hung)')
        ok = False
    if m:
        f = {k: v for k, v in re.findall(r'(\w+)=(\S+)', m.group(0))}
        queries, flushes, reads = int(f['queries']), int(f['flushes']), int(f['reads'])
        submissions = len(subs.read_text().splitlines()) if subs.exists() else -1
        bound = flushes + reads + 40 + queries // 10
        print(f'queries={queries} flushes={flushes} reads={reads} submissions={submissions} (at most {bound}; {submissions / max(queries, 1):.2f} per query)')
        if queries < 200:
            print('FAIL 1: fewer than 200 queries ran'); ok = False
        if f.get('glerror') != '0x0':
            print('FAIL 1: the client has a GL error', f.get('glerror')); ok = False
        if submissions < 0 or submissions > bound:
            print('FAIL 2: the driver was made to submit its batch per query'); ok = False
    bad = [l for l in (out / 'server.log').read_text(errors='replace').splitlines() if ERRORS.search(l) and not BENIGN.search(l)]
    for l in bad[:10]:
        print('  server:', l[:200])
    if bad:
        ok = False
    print('RESULT', 'PASS' if ok else 'FAIL')
    sys.exit(0 if ok == (a.expect == 'pass') else 1)


main()
