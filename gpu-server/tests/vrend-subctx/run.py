#!/usr/bin/env python3
"""Host test of vrend patch 0185: the console log says what a guest context did with its sub contexts.

  run.py --gpud PATH_TO_gpud-host --virgl-sysroot DIR --out DIR [--rounds 40] [--expect pass|fail]

tests/vrend-subctx/client.c is a GLES2 client with two EGL contexts on one connection (Mesa's virgl driver, vtest winsys in gpud's dialect): the second is a vrend sub context
(CREATE_SUB_CTX), every eglMakeCurrent between them is a SET_SUB_CTX, and eglDestroyContext of the second is a DESTROY_SUB_CTX.  Each context clears its own framebuffer object in its own
colour and reads a pixel back.  gpud-host is the host build of the real gpud with the in-process virgl renderer (meson -Dvirgl_gl=true -Dvkr_source=<virglrenderer with core/patches>),
vrend on Zink over lavapipe.

  1. the client exited 0: every read-back had its context's colour (the switches took), no GL error
  2. gpud's log has `gpud vrend: sub-ctx create ... sub=N ok` for the second context, `sub-ctx set ctx= sub= from=` lines for the first switches, and, once the client is gone, one
     `sub-ctx summary` line of that context with created >= 1, failed=0, destroyed >= 1, switched >= 2, missing=0, make_current_failed=0, and the counts of the client's switches
  3. no line of the log says FAILED or MISSING
Prints RESULT PASS or FAIL; exit status 0 when --expect holds (--expect fail: the mutant check, a gpud-host built without patch 0185 has none of the lines of 2 and must fail)."""
import argparse, os, re, signal, subprocess, sys, time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ERRORS = re.compile(r'illegal|virgl_error|context lost|ctx lost|AddressSanitizer|runtime error|Assertion|FATAL|SIGSEGV', re.I)
BENIGN = re.compile(r'failed to (?:get|read|open)\b.*(?:drm|render node|dri)|Failed to open|VK_ERROR_INCOMPATIBLE_DRIVER', re.I)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--gpud', required=True)
    ap.add_argument('--virgl-sysroot', required=True)
    ap.add_argument('--rounds', type=int, default=40)
    ap.add_argument('--icd', default='/usr/share/vulkan/icd.d/lvp_icd.json')
    ap.add_argument('--expect', choices=['pass', 'fail'], default='pass')
    ap.add_argument('--out', required=True)
    a = ap.parse_args()
    out = Path(a.out).resolve()
    out.mkdir(parents=True, exist_ok=True)
    client = out / 'client'
    subprocess.run(['gcc', '-O1', '-Wall', '-Wextra', '-Werror', '-o', client, HERE / 'client.c', '-lEGL', '-lGLESv2'], check=True)
    sock, rd = out / 'vt', out / 'rd'
    for p in (sock, rd):
        p.unlink(missing_ok=True)
    srv_env = dict(os.environ, PS5WL_GPUD_TEST_VIRGL='1', EGL_PLATFORM='surfaceless', MESA_LOADER_DRIVER_OVERRIDE='zink', LIBGL_ALWAYS_SOFTWARE='1', VK_ICD_FILENAMES=a.icd,
                   GALLIUM_THREAD='0', mesa_glthread='false')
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
            p = subprocess.run([str(client), 'subctx', str(a.rounds)], env=cl_env, capture_output=True, text=True, timeout=120)
            text, rc = p.stdout + p.stderr, p.returncode
        except subprocess.TimeoutExpired as e:
            text, rc = (e.stdout or b'').decode() + '\n(the client did not finish: a hang)', 1
        time.sleep(1.5)                                  # the connection's teardown prints the summary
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
        print('FAIL 1: the client failed (a switch between its contexts did not take, or it hung)')
        ok = False
    log = (out / 'server.log').read_text(errors='replace').splitlines()
    say = [l[l.index('sub-ctx'):] for l in log if 'gpud vrend: sub-ctx' in l]
    for l in say[:12]:
        print('  log:', l[:200])
    creates = [l for l in say if l.startswith('sub-ctx create') and re.search(r'sub=[1-9]\d* ok ', l)]
    sets = [l for l in say if l.startswith('sub-ctx set ctx=')]
    summaries = [l for l in say if l.startswith('sub-ctx summary') and 'created=' in l and not re.search(r'created=0 ', l)]
    if not creates:
        print('FAIL 2: no `sub-ctx create ... ok` line for the second context'); ok = False
    if not sets:
        print('FAIL 2: no `sub-ctx set` line'); ok = False
    if len(summaries) != 1:
        print(f'FAIL 2: {len(summaries)} summary lines of a context that created sub contexts, expected 1'); ok = False
    else:
        f = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', summaries[0])}
        want = a.rounds // 2
        if not (f['created'] >= 1 and f['failed'] == 0 and f['destroyed'] >= 1 and f['missing'] == 0 and f['make_current_failed'] == 0 and f['switched'] >= want):
            print('FAIL 2: the summary does not match the client:', summaries[0][:200]); ok = False
    if any('FAILED' in l or 'MISSING' in l for l in say):
        print('FAIL 3: the log reports a failed create or a missing sub context'); ok = False
    bad = [l for l in log if ERRORS.search(l) and not BENIGN.search(l)]
    for l in bad[:10]:
        print('  server:', l[:200])
    if bad:
        ok = False
    print('RESULT', 'PASS' if ok else 'FAIL')
    sys.exit(0 if ok == (a.expect == 'pass') else 1)


main()
