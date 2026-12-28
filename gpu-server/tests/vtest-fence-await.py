#!/usr/bin/env python3
"""gpud's fence thread tells the driver when it finds a guest's OpenGL fence not signalled (vrend 0242): the console's driver shows finished work up to 6 ms late otherwise (Mesa 0225).

One fenced batch of big draws through gpud, with a driver that counts the questions (fence-await-driver.c): the thread must ask while the GPU draws, no more often than it looks, and
stop when the fence has signalled.

usage: vtest-fence-await.py path/to/gpud-host path/to/fence-await-driver.so
"""
import importlib.util
import os
from pathlib import Path
import select
import sys
import tempfile
import time

spec = importlib.util.spec_from_file_location('vtest_gl_draw', Path(__file__).with_name('vtest-gl-draw.py'))
draw = importlib.util.module_from_spec(spec)
spec.loader.exec_module(draw)
SUBMIT2, SYNC_CREATE, SYNC_WAIT = 24, 19, 23
DRAWS = 40


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    draw.W = draw.H = 2048
    draw_programs, seen = draw.draw_programs, {}

    def fenced(a, programs):
        draw_programs(a, 1)
        asked = lambda: len(log.read_text().splitlines()) if log.exists() else 0
        a.send(SYNC_CREATE, [0, 0])
        sync, = a.recv(SYNC_CREATE, 1)
        words = draw.cmd(draw.DRAW_VBO, 0, [0, 4, 5, 0, 1, 0, 0, 0, 0, 0, 3, 0]) * DRAWS
        before, start = asked(), time.monotonic()
        a.send(SUBMIT2, [1, 1, 9, len(words), 9 + len(words), 1, 0, 0, 0] + words + [sync, 1, 0])
        a.send(SYNC_WAIT, [0, 10000, sync, 1, 0])
        a.recv(SYNC_WAIT, 0)
        fd = a.recv_fd()
        draw.check('the fence signals', bool(select.select([fd], [], [], 10)[0]))
        os.close(fd)
        seen.update(ms=(time.monotonic() - start) * 1000, asked=asked() - before)
        done = asked()
        time.sleep(0.05)
        seen['after'] = asked() - done

    draw.draw_programs = fenced
    with tempfile.TemporaryDirectory(prefix='fence-await-', dir=os.environ.get('TMPDIR', '.')) as d:
        log = Path(d) / 'asked'
        os.environ.update(LD_PRELOAD=str(Path(sys.argv.pop()).resolve()), PS5WL_TEST_AWAIT_LOG=str(log))
        rc = draw.main()
    print('the batch took %(ms).1f ms; asked %(asked)d times meanwhile, %(after)d after it' % seen)
    if rc or not 0 < seen['asked'] <= seen['ms'] * 4 + 1 or seen['after'] > 1:
        print('FAILED: vtest-fence-await')
        return 1
    print('vtest-fence-await: PASS')
    return 0


if __name__ == '__main__':
    sys.exit(main())
