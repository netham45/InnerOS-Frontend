#!/usr/bin/env python3
"""Host check: GL through guest-style Zink on the Venus ICD (vtest -> gpud-host -> vkr -> lavapipe) instead of virgl/vrend.

  env/run python3 conformance/venus_gl.py [--frames 120] [--keep 300] [--out DIR]

Runs conformance/tools/drawstorm (EGL surfaceless) in two client setups, each against its own gpud-host:
  zink-venus  MESA_LOADER_DRIVER_OVERRIDE=zink, VK_ICD_FILENAMES=<Venus ICD>, VN_DEBUG=vtest (what the console guest sets per process)
  virgl       the usual virpipe path (vrend in gpud), for comparison
for the modes wr (GL 3.3 core) and hl (compatibility profile, fixed function), checks that every run completes and that the zink-venus
runs report a Zink renderer on the Venus device; then keep (one new game-sized program linked and kept per frame) with the server's RSS
before and after: what one more shader program costs the server process on each path.  Prints VENUS_GL_RESULT PASS|FAIL.
Host only: lavapipe is a CPU device, which Zink takes only with LIBGL_ALWAYS_SOFTWARE=1; on the console Venus forwards RADV (a GPU)."""
import argparse, os, subprocess, sys, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'conformance'))
import run  # noqa: E402
import pmem  # noqa: E402

WORK = ROOT / 'build/pmem'


def zink_venus_env(server):
    env = dict(os.environ)
    for k in ('LD_LIBRARY_PATH', 'GALLIUM_DRIVER'):
        env.pop(k, None)
    env.update(EGL_PLATFORM='surfaceless', MESA_LOADER_DRIVER_OVERRIDE='zink', VK_ICD_FILENAMES=str(run.VENUS_ICD), VN_DEBUG='vtest',
               VTEST_SOCKET_NAME=str(server.vt), LIBGL_ALWAYS_SOFTWARE='1')
    env['LD_LIBRARY_PATH'] = ':'.join(run.libdirs(run.ZINK) + [str(run.VKLOADER), str(run.SYSROOT_LIB), str(run.DRM_LIB)])
    return env


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--frames', type=int, default=120)
    ap.add_argument('--keep', type=int, default=300, help='programs linked and kept in the keep run')
    ap.add_argument('--out', default=str(WORK / 'venus-gl'))
    ap.add_argument('--gpud', help='gpud-host-inplace build (the console route); default: the harness gpud-host')
    a = ap.parse_args()
    if os.environ.get('PS5WL_BUILD_ENV') != '1':
        sys.exit('venus_gl.py: run through env/run')
    import drawgrowth  # builds conformance/tools/drawstorm
    drawgrowth.build_helpers()
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    ok = True
    for setup in ('zink-venus', 'virgl'):
        (out / setup).mkdir(parents=True, exist_ok=True)
        if a.gpud:
            run.GPUD_INPLACE = Path(a.gpud).resolve()
        server = run.Server(out / setup, open(out / f'gpud-{setup}.log', 'ab'), inplace=bool(a.gpud), arm=setup == 'virgl')
        server.start()
        try:
            for mode, draws, frames in (('wr', 100, a.frames), ('hl', 200, a.frames), ('keep', 1, a.keep)):
                env = zink_venus_env(server) if setup == 'zink-venus' else run.client_env('gles-gpud', server)
                before = pmem.sample(server.proc.pid)
                t0 = time.monotonic()
                p = subprocess.run([str(WORK / 'drawstorm'), mode, str(frames), str(draws)], env=env, capture_output=True, text=True,
                                   timeout=1200)
                secs = time.monotonic() - t0
                time.sleep(0.3)
                died = server.proc.poll()
                renderer = next((l for l in p.stdout.split('\n') if l.startswith('drawstorm renderer=')), 'no renderer line')
                done = any(l.startswith('drawstorm done') for l in p.stdout.split('\n'))
                good = died is None and p.returncode == 0 and done and (setup != 'zink-venus' or 'zink' in renderer.lower())
                ok &= good
                per = ''
                if died is not None:
                    per = f' GPUD DIED (exit {died})'
                elif mode == 'keep':
                    grow = (pmem.sample(server.proc.pid)['rss_kib'] - before['rss_kib']) * 1024
                    per = f' server RSS {grow / 2**20:+.1f} MiB = {grow / frames:.0f} B/program'
                print(f'{setup} {mode}: rc={p.returncode} {secs:.1f} s{per} {renderer[:110]} {"OK" if good else "FAIL"}', flush=True)
                if not good:
                    print('   stderr:', p.stderr.strip()[-800:])
                if died is not None:
                    break
        finally:
            server.stop()
    print(f'VENUS_GL_RESULT {"PASS" if ok else "FAIL"}')
    sys.exit(0 if ok else 1)


if __name__ == '__main__':
    main()
