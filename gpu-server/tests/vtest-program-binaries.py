#!/usr/bin/env python3
"""Stored GL programs over several runs of gpud (patches 0177 and 0228): a program a run linked is loaded by the next one, and a driver that takes none of the stored binaries has the
programs linked again before a draw needs them.  The host GL is Zink over lavapipe; ZINK_DEBUG=compact makes it another driver (Mesa hashes that switch into the name of its binaries).

  run 1  driver A, nothing stored: every program is linked and stored with what its link needs
  run 2  driver A: every program is loaded, no file changes but in its time
  run 3  driver B, the first draw waits as the desktop's does while Linux boots: every file is B's before it, with the time it had, and every draw loads its program
  run 4  driver B, files as older builds wrote them (the binary alone): loaded, and completed
  run 5  driver A, draws at once: linked again by whoever is first, every colour right

usage: vtest-program-binaries.py path/to/gpud-host
"""
import importlib.util
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

spec = importlib.util.spec_from_file_location('gl_draw', Path(__file__).with_name('vtest-gl-draw.py'))
gl = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gl)
TOTALS = re.compile(r'binary hit=(\d+) absent=(\d+) rejected=(\d+) saved=(\d+)')
HEADER, DRIVER = struct.Struct('=QQII'), 24     # struct vrend_binary_header; the driver's name at the start of the binary
PROGRAMS = gl.PROGRAMS + 1                      # the last one has transform feedback
STORED = 3 + 1                                  # the others are of three colours: the same GLSL is one file
check = gl.check


def draw_feedback(a):
    """A program whose vertex shader's position is captured: the varyings are part of its link."""
    words, length = gl.text_words(gl.VS)
    feedback = [16, 0, 0, 0, 0 | 0 << 8 | 4 << 10 | 0 << 13 | 0 << 16, 0]       # strides of the four buffers; output 0, four components at offset 0 of buffer 0, stream 0
    vs = gl.cmd(gl.CREATE_OBJECT, gl.OBJ_SHADER, [60, 0, length, 300, 1] + feedback + words)
    rc = gl.submit(a, gl.cmd(gl.CLEAR, 0, [4, gl.f(0.5), gl.f(0.5), gl.f(0.5), gl.f(1.0), 0, 0, 0]) + vs + gl.cmd(gl.BIND_SHADER, 0, [60, 0]) +
                   gl.cmd(gl.DRAW_VBO, 0, [0, 4, 5, 0, 1, 0, 0, 0, 0, 0, 3, 0]))
    pixel = gl.read_pixel(a, 301)
    i = gl.PROGRAMS - 1
    want = bytes((255 * (i % 3 == 2), 255 * (i % 3 == 1), 255 * (i % 3 == 0), 255))
    check('the program with transform feedback draws', rc == 0 and pixel == want, (rc, pixel.hex(), want.hex()))


def files(cache):
    """{name: (driver, has more than the binary, time)}"""
    found = {}
    for path in (cache / 'vrend-programs').glob('??/*.bin'):
        data = path.read_bytes()
        size = HEADER.unpack_from(data)[3]
        found[path.name] = (data[HEADER.size:HEADER.size + DRIVER], len(data) > HEADER.size + size, int(path.stat().st_mtime))
    return found


def run(exe, tmp, driver_b, before_draws=None):
    env = dict(os.environ, PS5WL_GPUD_TEST_VIRGL='1', mesa_glthread='false', GALLIUM_DRIVER='zink', LIBGL_ALWAYS_SOFTWARE='1', XDG_CACHE_HOME=str(tmp / 'cache'),
               MESA_SHADER_CACHE_DISABLE='false')
    env.setdefault('EGL_PLATFORM', 'surfaceless')
    env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
    env.pop('ZINK_DEBUG', None)
    if driver_b:
        env['ZINK_DEBUG'] = 'compact'
    log_path = tmp / 'log'
    with open(log_path, 'w') as log:
        server = subprocess.Popen([str(exe), str(tmp / 'vtest'), str(tmp / 'render')], env=env, stdout=log, stderr=subprocess.STDOUT)
        try:
            for _ in range(200):
                if (tmp / 'vtest').exists():
                    break
                time.sleep(0.05)
            a = gl.wire.Conn(tmp / 'vtest', 'programs', capset=2)
            if before_draws:
                before_draws()
            gl.draw_programs(a, gl.PROGRAMS)
            draw_feedback(a)
        finally:
            server.terminate()
            try:
                rc = server.wait(timeout=30)
            except subprocess.TimeoutExpired:
                server.kill()
                rc = 'did not end'
    text = log_path.read_text(errors='replace')
    totals = TOTALS.findall(text)
    check('gpud ends', rc in (0, -15), rc)
    if not totals:
        print(text[-4000:])
        raise RuntimeError('no totals line')
    for name in ('vtest', 'render'):
        (tmp / name).unlink(missing_ok=True)
    return dict(zip(('hit', 'absent', 'rejected', 'saved'), map(int, totals[-1])))


def main():
    exe = Path(sys.argv[1]).resolve()
    tmp = Path(tempfile.mkdtemp(prefix='vtest-programs-', dir=os.environ.get('TMPDIR', '.'))).resolve()
    cache = tmp / 'cache'
    cache.mkdir()
    all_hit = {'hit': PROGRAMS, 'absent': 0, 'rejected': 0, 'saved': 0}
    try:
        got = run(exe, tmp, False)
        first = files(cache)
        check('run 1 stores every program', got == {'hit': PROGRAMS - STORED, 'absent': STORED, 'rejected': 0, 'saved': STORED} and len(first) == STORED, (got, len(first)))
        check('run 1 stores what the links need', all(more for _, more, _ in first.values()))
        driver_a = {driver for driver, _, _ in first.values()}
        check('one driver, one name', len(driver_a) == 1)

        old = time.time() - 3600
        for path in (cache / 'vrend-programs').glob('??/*.bin'):
            os.utime(path, (old, old))
        got = run(exe, tmp, False)
        check('run 2 loads every program', got == all_hit, got)
        for path in (cache / 'vrend-programs').glob('??/*.bin'):
            os.utime(path, (old, old))

        def refreshed():
            deadline = time.time() + 60
            while time.time() < deadline and any(driver in driver_a for driver, _, _ in files(cache).values()):
                time.sleep(0.1)
            now = files(cache)
            check('run 3: another driver has every file before the first draw', now.keys() == first.keys() and all(driver not in driver_a and more for driver, more, _ in now.values()))
            check('run 3: the files keep their time', all(when == int(old) for _, _, when in now.values()))

        got = run(exe, tmp, True, refreshed)
        check('run 3: every draw loads its program', got == all_hit, got)

        for path in (cache / 'vrend-programs').glob('??/*.bin'):
            data = path.read_bytes()
            path.write_bytes(data[:HEADER.size + HEADER.unpack_from(data)[3]])
        got = run(exe, tmp, True)
        check('run 4: files of older builds are loaded', got == all_hit, got)
        check('run 4: and completed', all(more for _, more, _ in files(cache).values()))

        got = run(exe, tmp, False)
        last = files(cache)
        check('run 5: every file is the first driver\'s again', last.keys() == first.keys() and all(driver in driver_a and more for driver, more, _ in last.values()), got)
    finally:
        shutil.rmtree(tmp)
    if gl.failures:
        print('FAILED:', '; '.join(gl.failures))
        return 1
    print('vtest-program-binaries: PASS')
    return 0


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    sys.exit(main())
