#!/usr/bin/env python3
"""Host test of vrend's persistent program binaries (gpu-server patch 0177): the programs a run links are found again by the next run, however many there are, and the directory
stays under its cap.

  binary-cache.py --gpud PATH_TO_gpud-host --virgl-sysroot DIR --out DIR [--programs 40] [--cap-bytes N] [--expect pass|fail]

gpud-host is built with -DPS5WL_VREND_BINARY_CACHE=1 (the console's build has the cache; with --cap-bytes also -DVREND_BINARY_CAP=N).  tests/vrend-async/programs.c on Mesa's virgl
driver (the vtest winsys in gpud's dialect) links --programs programs that differ in their fragment shader, draws with each and checks the pixels.  gpud runs twice over one
XDG_CACHE_HOME (the directory the cache lives in), and each run's totals line ("vrend: gl-jobs total ... binary hit= absent= rejected= saved= ...", written when gpud stops) is read.

  run 1 (empty directory): every program is a miss and is saved, nothing is a hit
  run 2 (the files of run 1): every program is a hit, nothing is saved, rejected or absent; the directory holds one file per program (the first layout had 1024 slots addressed by
         10 bits of the key: two programs of a slot replaced each other, and with the programs of a game and the desktop most of a run's programs were relinked by the next run)
  with --cap-bytes: the eviction.  Files are removed when a save takes the directory past the cap, the directory ends at or under it, every pixel is right, and run 2 still finds
         some of the programs (the recent ones).
Prints RESULT PASS or FAIL; exit status 0 when --expect holds (--expect fail: the mutant check)."""
import argparse, os, re, shutil, signal, subprocess, sys, time
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOTALS = re.compile(r'binary hit=(\d+) absent=(\d+) rejected=(\d+) saved=(\d+) too_big=(\d+) evicted=(\d+) MiB=(\d+)')
ERRORS = re.compile(r'illegal|virgl_error|GL error|context lost|ctx lost|Error linking|Shader failed|AddressSanitizer|runtime error|Assertion|FATAL|SIGSEGV', re.I)


def one_run(a, out, n):
    sock, rd = out / f'vt{n}', out / f'rd{n}'
    for p in (sock, rd):
        p.unlink(missing_ok=True)
    env = dict(os.environ, PS5WL_GPUD_TEST_VIRGL='1', EGL_PLATFORM='surfaceless', MESA_LOADER_DRIVER_OVERRIDE='zink', LIBGL_ALWAYS_SOFTWARE='1', VK_ICD_FILENAMES=a.icd,
               XDG_CACHE_HOME=str(out / 'xdg'), mesa_glthread='false')
    if a.extra_ld:
        env['LD_LIBRARY_PATH'] = a.extra_ld + ':' + env.get('LD_LIBRARY_PATH', '')
    log = open(out / f'server{n}.log', 'w')
    server = subprocess.Popen([a.gpud, str(sock), str(rd)], env=env, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
    try:
        for _ in range(100):
            if sock.exists():
                break
            time.sleep(0.2)
        else:
            sys.exit('gpud-host did not come up')
        cl_env = dict(os.environ, EGL_PLATFORM='surfaceless', LIBGL_ALWAYS_SOFTWARE='1', GALLIUM_DRIVER='virpipe', VTEST_GPUD_DIALECT='1', VTEST_SOCKET_NAME=str(sock),
                      MESA_SHADER_CACHE_DISABLE='true', LD_LIBRARY_PATH=a.virgl_sysroot + ':' + a.extra_ld)
        # with a cap the programs do not all fit: run 2 asks for them in the opposite order, so that the files the eviction left (the recent ones) are asked for first
        args = [str(out / 'programs'), f'run{n}', str(a.programs)] + (['reverse'] if a.cap_bytes and n == 2 else [])
        p = subprocess.run(args, env=cl_env, capture_output=True, text=True, timeout=300)
        print(p.stdout.strip() or p.stderr.strip())
        client_ok = p.returncode == 0 and 'mismatches=0 ' in p.stdout
    finally:
        try:
            os.killpg(server.pid, signal.SIGTERM)
            server.wait(timeout=30)
        except ProcessLookupError:
            pass
        except subprocess.TimeoutExpired:
            os.killpg(server.pid, signal.SIGKILL)
        log.close()
    text = (out / f'server{n}.log').read_text(errors='replace')
    totals = [tuple(map(int, m.groups())) for m in TOTALS.finditer(text)]
    bad = [l for l in text.splitlines() if ERRORS.search(l)]
    return client_ok, (totals[-1] if totals else None), bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--gpud', required=True)
    ap.add_argument('--virgl-sysroot', required=True)
    ap.add_argument('--programs', type=int, default=40)
    ap.add_argument('--cap-bytes', type=int, default=0)
    ap.add_argument('--icd', default='/usr/share/vulkan/icd.d/lvp_icd.json')
    ap.add_argument('--extra-ld', default='')
    ap.add_argument('--expect', choices=['pass', 'fail'], default='pass')
    ap.add_argument('--out', required=True)
    a = ap.parse_args()
    out = Path(a.out)
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    subprocess.run(['gcc', '-O1', '-Wall', '-Wextra', '-Werror', '-o', out / 'programs', HERE / 'programs.c', '-lEGL', '-lGLESv2'], check=True)

    ok = True
    results = []
    for n in (1, 2):
        client_ok, totals, bad = one_run(a, out, n)
        results.append(totals)
        print(f'run {n}: binary hit/absent/rejected/saved/too_big/evicted/MiB =', totals)
        if not client_ok:
            print(f'FAIL: run {n}: a pixel was wrong, or the client failed'); ok = False
        if totals is None:
            print(f'FAIL: run {n}: gpud wrote no totals line'); ok = False
        for l in bad[:10]:
            print('  server:', l[:200])
        if bad:
            ok = False
    files = list((out / 'xdg' / 'vrend-programs').glob('*/*.bin'))
    size = sum(f.stat().st_size for f in files)
    print(f'directory: {len(files)} files, {size} bytes')
    if all(results):
        (h1, ab1, rj1, sv1, big1, ev1, _), (h2, ab2, rj2, sv2, big2, ev2, _) = results
        if h1 != 0 or sv1 < a.programs:
            print('FAIL: run 1 (empty directory) must save every program and hit none'); ok = False
        if a.cap_bytes:
            if ev1 + ev2 == 0 or size > a.cap_bytes:
                print('FAIL: the directory was not kept under its cap'); ok = False
            if h2 == 0:
                print('FAIL: run 2 found none of the programs (the recent ones must survive the eviction)'); ok = False
        else:
            if h2 < a.programs or sv2 != 0 or rj2 != 0 or ab2 != 0:
                print('FAIL: run 2 must find every program of run 1 and save nothing'); ok = False
            if len(files) < a.programs:
                print('FAIL: the directory holds fewer files than programs'); ok = False
    print('RESULT', 'PASS' if ok else 'FAIL')
    sys.exit(0 if ok == (a.expect == 'pass') else 1)


main()
