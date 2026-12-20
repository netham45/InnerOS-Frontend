#!/usr/bin/env python3
"""A connection that dropped a shared resource its renderer state still referenced stays under virgl_lock only until that state lets go of it (gpud virgl_retained_prune).

usage: vtest-retained-bindings.py PATH_TO_gpud-host

The class cannot be made on this host (a scanout alias, a blob, mapped backing: gpud cannot model the bindings of those and keeps the connection's streams under the lock), so
PS5WL_TEST_NO_WATCH makes an ordinary shared framebuffer one.  Connection A creates F and shares it with B, binds it as its render target (the surface object references F),
drops it, then clears a private target G (F is no longer the render target but the surface object still references it), destroys the surface object and clears again.
PS5WL_TEST_DECODE_LOG says for every stream of A whether it was decoded outside the lock.
Expected: o (before the drop: F is a plain shared resource), o (F bound), u (right after the drop and with the surface object alive), u (the destroy stream itself: the claim comes
before the decode), o (the state lets go: the connection is out of the lock again).  Before the prune the last one was u for good."""
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('lockconc', HERE / 'vtest-virgl-lock-concurrency.py')
lc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lc)


def retire(sock, ident):
    lc.wait_timeline_point(sock, ident)
    lc.send(sock, 20, [ident])


def clear_on(sock, target):
    return lc.submit_timeline_point(sock, [*lc.bind_framebuffer(target), *lc.clear_words(0x3f800000, 0)])


def decodes(path):
    try:
        return [l.split()[1] for l in path.read_text().splitlines() if l.startswith('retained-a ')]
    except FileNotFoundError:
        return []


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    root = HERE.parents[1]
    with tempfile.TemporaryDirectory(prefix='retained-bindings-', dir=root / 'build') as scratch:
        work = Path(scratch)
        dlog = work / 'decode'
        env = dict(os.environ, PS5WL_GPUD_TEST_VIRGL='1', GALLIUM_DRIVER='zink', LIBGL_ALWAYS_SOFTWARE='true', mesa_glthread='false', EGL_PLATFORM='surfaceless',
                   VK_ICD_FILENAMES=os.environ.get('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json'), VIRGL_LOG_LEVEL='warning',
                   PS5WL_TEST_NO_WATCH='1', PS5WL_TEST_DECODE_LOG=str(dlog))
        with (work / 'gpud.log').open('w') as output:
            server = subprocess.Popen([sys.argv[1], str(work / 'vtest'), str(work / 'render')], env=env, stdout=output, stderr=output)
            try:
                for _ in range(1200):
                    if (work / 'vtest').exists():
                        break
                    if server.poll() is not None:
                        sys.exit('gpud exited during startup')
                    time.sleep(.05)
                else:
                    sys.exit('vtest did not start')
                path = work / 'vtest'
                f, g = 9600, 9601
                with lc.context(path, 'retained-a') as a, lc.context(path, 'retained-b') as b:
                    lc.allocate_framebuffer(a, f)
                    lc.allocate_framebuffer(a, g)
                    lc.send(b, lc.ATTACH_GLOBAL, [f])
                    if lc.receive(b, lc.ATTACH_GLOBAL, 1) != (0,):
                        sys.exit('could not share the framebuffer')
                    retire(a, clear_on(a, g))
                    retire(a, clear_on(a, f))
                    lc.send(a, 3, [f])                      # RESOURCE_UNREF
                    lc.send(a, 10)
                    lc.receive(a, 10, 0)
                    retire(a, clear_on(a, g))               # F is not the render target any more; the surface object still references it
                    retire(a, lc.submit_timeline_point(a, [3 | (8 << 8) | (1 << 16), f]))   # DESTROY_OBJECT surface
                    retire(a, clear_on(a, g))
                    got = ''.join(decodes(dlog))
                    # a burst: far more detached resources than the table of the first version held (64); once their surface objects are destroyed the connection must be out of the lock
                    many = list(range(9700, 9700 + 100))
                    for t in many:
                        lc.allocate_framebuffer(a, t)
                        lc.send(b, lc.ATTACH_GLOBAL, [t])
                        if lc.receive(b, lc.ATTACH_GLOBAL, 1) != (0,):
                            sys.exit('could not share a burst framebuffer')
                        retire(a, clear_on(a, t))
                    for t in many:
                        lc.send(a, 3, [t])
                    lc.send(a, 10)
                    lc.receive(a, 10, 0)
                    retire(a, clear_on(a, g))
                    retire(a, lc.submit_timeline_point(a, [w for t in many for w in (3 | (8 << 8) | (1 << 16), t)]))
                    retire(a, clear_on(a, g))
                    burst = ''.join(decodes(dlog))[len(got):]
            finally:
                server.terminate()
                server.wait(timeout=20)
        want = 'oouuo'
        print('decodes of connection A (o outside the lock, u under it):', got, 'expected', want, '; the burst of 100 detached resources, then the last stream (must be o):', burst[-4:])
        if got != want or not burst.endswith('o') or 'u' not in burst:
            print('FAIL')
            sys.exit(1)
        print('VTEST_RETAINED_BINDINGS_RESULT PASS')


if __name__ == '__main__':
    main()
