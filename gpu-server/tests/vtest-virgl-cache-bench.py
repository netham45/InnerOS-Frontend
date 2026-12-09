#!/usr/bin/env python3
"""Time identical vrend/Zink GLSL links and first draws in two fresh gpud processes.

Usage: python3 gpu-server/tests/vtest-virgl-cache-bench.py /path/to/gpud-host
Host lavapipe is a control, not a PS5 RADV/ACO latency measurement. A warm
cache result is evidence only when the pinned PS5 binary is measured as well.
"""
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

SOURCE = Path(__file__).with_name('vtest-virgl-lock-concurrency.py')
spec = importlib.util.spec_from_file_location('virgl_fixture', SOURCE)
fixture = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fixture)


def cache_bytes(path):
    return sum(p.stat().st_size for p in path.rglob('*') if p.is_file())


def run_once(executable, root, cache, trial):
    work = root / f'gpud-{trial}'
    work.mkdir()
    env = dict(os.environ)
    env.update(PS5WL_GPUD_TEST_VIRGL='1', GALLIUM_DRIVER='zink',
               LIBGL_ALWAYS_SOFTWARE='true', EGL_PLATFORM='surfaceless',
               MESA_SHADER_CACHE_DIR=str(cache), XDG_CACHE_HOME=str(cache),
               MESA_DISK_CACHE_DATABASE='1', MESA_DISK_CACHE_DATABASE_NUM_PARTS='1',
               MESA_SHADER_CACHE_DISABLE='0')
    env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
    with (work / 'gpud.log').open('w') as log:
        server = subprocess.Popen([str(executable), str(work / 'vtest'), str(work / 'render')],
                                  env=env, stdout=log, stderr=log)
        try:
            deadline = time.monotonic() + 5
            while not (work / 'vtest').exists():
                if server.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError(f'gpud {trial} did not start; see {work / "gpud.log"}')
                time.sleep(.01)
            with fixture.context(work / 'vtest', f'cache-bench-{trial}') as sock:
                setup_start = time.monotonic_ns()
                fixture.setup_triangle(sock, 901, 902)
                setup_ms = (time.monotonic_ns() - setup_start) / 1e6
                draw_start = time.monotonic_ns()
                fence = fixture.draw_red_frame(sock)
                fixture.wait_timeline_point(sock, fence)
                first_ms = (time.monotonic_ns() - draw_start) / 1e6
                fixture.read_red_frame(sock, 901)
                second_start = time.monotonic_ns()
                fence = fixture.draw_red_frame(sock)
                fixture.wait_timeline_point(sock, fence)
                second_ms = (time.monotonic_ns() - second_start) / 1e6
            return setup_ms, first_ms, second_ms
        except BaseException:
            log.flush()
            print((work / 'gpud.log').read_text(errors='replace')[-5000:], file=sys.stderr)
            raise
        finally:
            server.terminate()
            try:
                server.wait(timeout=3)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()


def main(executable):
    with tempfile.TemporaryDirectory(prefix='vrend-cache-bench-') as scratch:
        root = Path(scratch)
        cache = root / 'cache'
        cache.mkdir(mode=0o700)
        for trial in ('cold', 'warm'):
            before = cache_bytes(cache)
            setup_ms, first_ms, second_ms = run_once(executable, root, cache, trial)
            # Asynchronous Mesa writes may still be draining after drawing;
            # only report observed bytes, never claim a hit from elapsed time.
            after = cache_bytes(cache)
            print(f'{trial}: setup_ms={setup_ms:.2f} first_draw_ms={first_ms:.2f} '
                  f'second_draw_ms={second_ms:.2f} cache_bytes={before}->{after}')
        if not cache_bytes(cache):
            raise RuntimeError('no on-disk Mesa cache data observed; warm run was not validated')


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    main(Path(sys.argv[1]).resolve())
