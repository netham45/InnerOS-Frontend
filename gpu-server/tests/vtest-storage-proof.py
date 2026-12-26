#!/usr/bin/env python3
"""The proofs of an OpenGL texture on guest pages (CREATE_GLOBAL_STORAGE): OWNER when its last reference is gone, PAGES when no GPU import maps them.

usage: vtest-storage-proof.py path/to/gpud-host path/to/vulkan-layer-dir layer-name path/to/layer.so

A desktop frees its screen-sized textures and makes new ones at a mode change.  The driver keeps a freed import until the GPU has passed
everything submitted before the free, by any context (Mesa patch 0199), and gpud keeps the pages mapped and claimed until then.  A proof
sent earlier gives the guest pages it hands out again at once, and gpud refuses the new texture (EINVAL: the page is still handed over).
- a texture is freed while another context's copies run: PAGES is DONE only once its pages are unmapped;
- the same pages are then accepted for a new texture, every time;
- a connection that closes its context (CLOSE) proves no page early either;
- a connection that is lost without any proof (the core's creating connection): LOST is pending while another context has the texture, proves no
  page early, and then every texture and buffer it made comes back;
- a texture that a context sampled, and then dropped, comes back although nothing else is ever bound to that texture unit, whether the
  context goes on submitting or goes idle (pf296: KWin's effect textures never came back), and when it was another GL context of the same
  connection that sampled it and only the connection's current one goes on (a program with several);
- a texture comes back while an idle context has it on its list of needed barriers (Mesa patch 0208): that context copied from it while another
  one sampled it.  Both contexts draw on afterwards;
- vertex, index, storage and image buffers come back too (renderer patch 0229, Mesa patch 0214), whether never used or drawn with last by a context that then does nothing:
  a program's 96 KiB vertex buffer once kept its memory for minutes because no program made another buffer.  Contexts of one process share their GL objects.
It needs a Zink that takes guest storage (Mesa patch 0198) and a Vulkan driver, or a layer over lavapipe, that reports host-pointer imports
to gpud as the PS5's RADV does; exit 77 without them.
"""
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

spec = importlib.util.spec_from_file_location('guest_pages', Path(__file__).with_name('vtest-guest-pages.py'))
gp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gp)
spec = importlib.util.spec_from_file_location('gl_draw', Path(__file__).with_name('vtest-gl-draw.py'))
gl = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gl)
SUBMIT_CMD, ATTACH_GLOBAL, CREATE_GLOBAL, GET_STATUS = 6, 0x101, 0x102, 0x109
PARAM_RETIRE_PROOF = 0x10A5
PARAM_RETIRE_LOST = 0x10A9
REF, OWNER, CLOSE, PAGES, LOST, DONE, PENDING = 1, 3, 4, 7, 8, 0, 1
RESOURCE_COPY_REGION, SET_INDEX_BUFFER, SET_SHADER_BUFFERS, SET_SHADER_IMAGES = 17, 11, 34, 35
LAYOUT, VERTICES = 5, 921      # vertex layout and buffer that `busy` draws with
MIB = 1 << 20
W, H = 3840, 2160
TEXTURE = [2, 67, 0xa, W, H, 1, 1, 0, 0, 0]    # PIPE_TEXTURE_2D, R8G8B8A8_UNORM, sampler view | render target
ROUNDS = 40


def main():
    exe = Path(sys.argv[1]).resolve()
    tmp = Path(tempfile.mkdtemp(prefix='vtest-storage-proof-', dir=os.environ.get('TMPDIR', '.')))
    guest = tmp / 'guest-ram'
    with open(guest, 'wb') as f:
        f.truncate(2048 * MIB)
    env = dict(os.environ, GPUD_GUEST_MEM=str(guest), PS5WL_GPUD_TEST_VIRGL='1', VK_ADD_LAYER_PATH=sys.argv[2],
               VK_INSTANCE_LAYERS=sys.argv[3], PS5WL_VULKAN_LIBRARY=str(Path(sys.argv[4]).resolve()))
    env.setdefault('EGL_PLATFORM', 'surfaceless')
    env.setdefault('VK_DRIVER_FILES', '/usr/share/vulkan/icd.d/lvp_icd.json')
    log = open(tmp / 'log', 'w+')
    server = subprocess.Popen([str(exe), str(tmp / 'vtest'), str(tmp / 'render')], env=env, stderr=log)
    try:
        for _ in range(200):
            if (tmp / 'vtest').exists():
                break
            if server.poll() is not None:
                raise RuntimeError('gpud-host exited')
            time.sleep(0.05)
        pool = gp.Conn(tmp / 'vtest', 'pool')
        pool.send(gp.SET_LIMITS, [1 << 30, 0, 1 << 30, 0])
        assert pool.recv(gp.SET_LIMITS, 1) == (0,)
        for i in range(256 * MIB // gp.CHUNK):
            assert gp.run_chunks(pool, gp.POOL_GIVE, [i], gp.chunk_runs(i)) == [(0,)]
        def context(name):
            conn = gp.Conn(tmp / 'vtest', name, capset=2)
            conn.send(gp.GET_PARAM, [PARAM_RETIRE_PROOF])
            assert conn.recv(gp.GET_PARAM, 2) == (1, 3)
            conn.nonce = 0
            return conn

        anchor, busy = context('anchor'), context('busy')
        # A new GL context makes small buffers of its own: ordinary textures first, so that neither the size probe nor a hand-over meets them.
        for n, conn in enumerate((anchor, busy)):
            conn.send(CREATE_GLOBAL, [1 + n] + TEXTURE)
            assert conn.recv(CREATE_GLOBAL, 1) == (0,)
        size = 0
        for _ in range(8):
            pool.send(gp.SIZE_3D, [0] + TEXTURE)
            status, lo, hi, _ = pool.recv(gp.SIZE_3D, 4)
            size = max(size, (lo | hi << 32) + 0xffff & ~0xffff)
        if status or size < W * H * 4:
            print('SKIP: this GL driver takes no guest storage', status, size)
            return 77

        def mapped():
            pool.send(gp.PAGES_RELEASE)
            _, low, high = pool.recv(gp.PAGES_RELEASE, 3)
            return low | high << 32

        def create(conn, ident, slot):
            return gp.run_chunks(conn, gp.CREATE_STORAGE, [ident] + TEXTURE, [(768 * MIB + slot * 64 * MIB, size)])[-1][0]

        def retire(conn, kind, ident, seconds=20):
            """The final answer, and how long it was pending."""
            conn.nonce += 1
            start = time.monotonic()
            while True:
                conn.send(gp.RETIRE, [kind, ident, conn.nonce, 0])
                answer = conn.recv(gp.RETIRE, 5)[0]
                if answer != PENDING or time.monotonic() - start > seconds:
                    return answer, time.monotonic() - start
                time.sleep(0.001)

        def released(ident, seconds=20, work=None, kind=PAGES):
            """Seconds until the pages are proved unmapped after the reference went; None: not in time."""
            start = time.monotonic()
            while True:
                pool.send(gp.RETIRE, [kind, ident, 1, 0])
                answer = pool.recv(gp.RETIRE, 5)[0]
                if answer != PENDING or time.monotonic() - start > seconds:
                    return time.monotonic() - start if answer == DONE else None
                if work:
                    work()
                time.sleep(0.001)

        for ident, slot in ((11, 0), (12, 1)):
            assert create(anchor, ident, slot) == 0
            busy.send(ATTACH_GLOBAL, [ident])
            assert busy.recv(ATTACH_GLOBAL, 1) == (0,)
        copy = [RESOURCE_COPY_REGION | 13 << 16, 12, 0, 0, 0, 0, 11, 0, 0, 0, 0, W, H, 1]
        base = mapped()
        held = refused = 0
        slowest = 0.0
        for n in range(ROUNDS):
            ident = 100 + n
            status = create(anchor, ident, 2)
            refused += status != 0
            if status:
                time.sleep(0.2)
                continue
            busy.send(SUBMIT_CMD, copy * 8)
            busy.send(GET_STATUS)
            assert busy.recv(GET_STATUS, 1) == (0,)
            assert retire(anchor, OWNER, ident)[0] == DONE
            seconds = released(ident)
            assert seconds is not None
            slowest = max(slowest, seconds)
            held += mapped() != base
        gp.check('a proved texture is unmapped', held == 0, '%d of %d still mapped at DONE, slowest proof %.1f ms' % (held, ROUNDS, slowest * 1e3))
        gp.check('its pages are accepted for the next texture', refused == 0, '%d of %d creates refused' % (refused, ROUNDS))

        time.sleep(0.2)
        closing = context('closing')
        assert create(closing, 900, 3) == 0
        busy.send(SUBMIT_CMD, copy * 8)
        busy.send(GET_STATUS)
        assert busy.recv(GET_STATUS, 1) == (0,)
        assert retire(closing, CLOSE, 0)[0] == DONE
        seconds = released(900)
        gp.check('a closed context\'s texture is unmapped at DONE', seconds is not None and mapped() == base, 'after %s s' % seconds)

        time.sleep(0.2)
        base = mapped()
        pool.send(gp.GET_PARAM, [PARAM_RETIRE_LOST])
        assert pool.recv(gp.GET_PARAM, 2) == (1, 1)
        losing = context('losing')
        assert create(losing, 901, 3) == 0 and create(losing, 902, 4) == 0
        importer = context('importer')
        importer.send(ATTACH_GLOBAL, [901])
        assert importer.recv(ATTACH_GLOBAL, 1) == (0,)
        busy.send(SUBMIT_CMD, copy * 8)
        busy.send(GET_STATUS)
        assert busy.recv(GET_STATUS, 1) == (0,)
        losing.s.close()
        seconds = released(902, 5, kind=LOST)
        gp.check('a lost connection\'s texture is unmapped at DONE', seconds is not None and mapped() - base <= size, 'after %s s' % seconds)
        gp.check('one that another context has is not', released(901, 0.3, kind=LOST) is None and mapped() > base)
        importer.s.close()
        seconds = released(901, 5, kind=LOST)
        gp.check('it comes back once that one\'s connection is gone too', seconds is not None and mapped() == base, 'after %s s' % seconds)
        assert create(anchor, 903, 3) == 0 and retire(anchor, OWNER, 903)[0] == DONE and released(903) is not None

        def submit(words):
            busy.send(SUBMIT_CMD, words)
            busy.send(GET_STATUS)
            assert busy.recv(GET_STATUS, 1) == (0,)

        CREATE_OBJECT, DESTROY_OBJECT, SET_SAMPLER_VIEWS, VIEW = 1, 3, 10, 6
        SET_SUB_CTX, CREATE_SUB_CTX = 28, 29
        submit([CREATE_SUB_CTX | 1 << 16, 1, CREATE_SUB_CTX | 1 << 16, 2])
        for ident, name, work, sub, after in ((910, 'submitting', lambda: submit(copy), 0, 0), (911, 'idle', None, 0, 0),
                                              (913, 'other, idle', lambda: submit(copy), 1, 2)):
            assert create(anchor, ident, 4) == 0
            busy.send(ATTACH_GLOBAL, [ident])
            assert busy.recv(ATTACH_GLOBAL, 1) == (0,)
            submit([SET_SUB_CTX | 1 << 16, sub,
                    CREATE_OBJECT | VIEW << 8 | 6 << 16, ident, ident, 67 | 2 << 24, 0, 0, 0x688,      # a view of the texture, R G B A
                    SET_SAMPLER_VIEWS | 3 << 16, 1, 0, ident, SET_SAMPLER_VIEWS | 3 << 16, 1, 0, 0,    # sampled by a fragment shader, then not
                    DESTROY_OBJECT | VIEW << 8 | 1 << 16, ident, SET_SUB_CTX | 1 << 16, after])
            assert retire(busy, REF, ident)[0] == DONE and retire(anchor, OWNER, ident)[0] == DONE
            seconds = released(ident, 5, work)
            gp.check('a texture the %s context no longer samples comes back' % name, seconds is not None, 'after %s s' % seconds)
            if seconds is None:
                break

        submit([SET_SUB_CTX | 1 << 16, 0])

        OBJ_SAMPLER_STATE, BIND_SAMPLER_STATES = 7, 18
        cmd, f = gl.cmd, gl.f
        for conn, rt in ((busy, 920), (anchor, 930)):    # a 16x16 target and a program that samples unit 0, in either context
            assert gl.status(conn, CREATE_GLOBAL, [rt, 2, gl.FORMAT_B8G8R8A8, 0xa, 16, 16, 1, 1, 0, 0, 0]) == 0
            assert gl.status(conn, CREATE_GLOBAL, [rt + 1, 0, gl.FORMAT_R8, 1 << 4, 64, 1, 1, 1, 0, 0, 0]) == 0
            quad = [f(v) for v in (-1, -1, 0, 1, 1, -1, 0, 1, -1, 1, 0, 1, 1, 1, 0, 1)]
            setup = (cmd(gl.CREATE_OBJECT, gl.OBJ_SURFACE, [1, rt, gl.FORMAT_B8G8R8A8, 0, 0]) +
                     cmd(gl.CREATE_OBJECT, gl.OBJ_BLEND, [2, 0, 0, 0xf << 27] + [0] * 7) + cmd(gl.CREATE_OBJECT, gl.OBJ_DSA, [3, 0, 0, 0, 0]) +
                     cmd(gl.CREATE_OBJECT, gl.OBJ_RASTERIZER, [4, (1 << 1) | (1 << 29), f(1.0), 0, 0, f(1.0), 0, 0, 0]) +
                     cmd(gl.CREATE_OBJECT, gl.OBJ_VERTEX_ELEMENTS, [5, 0, 0, 0, gl.FORMAT_R32G32B32A32_FLOAT]) +
                     cmd(gl.CREATE_OBJECT, OBJ_SAMPLER_STATE, [8, 0, 0, 0, 0, 0, 0, 0, 0]) +
                     cmd(gl.BIND_OBJECT, gl.OBJ_BLEND, [2]) + cmd(gl.BIND_OBJECT, gl.OBJ_DSA, [3]) + cmd(gl.BIND_OBJECT, gl.OBJ_RASTERIZER, [4]) +
                     cmd(gl.BIND_OBJECT, gl.OBJ_VERTEX_ELEMENTS, [5]) + cmd(BIND_SAMPLER_STATES, 0, [1, 0, 8]) +
                     cmd(gl.SET_FRAMEBUFFER, 0, [1, 0, 1]) + cmd(gl.SET_VIEWPORT, 0, [0, f(8), f(8), f(0.5), f(8), f(8), f(0.5)]) +
                     cmd(gl.INLINE_WRITE, 0, [rt + 1, 0, 0, 0, 0, 0, 0, 0, 64, 1, 1] + quad) + cmd(gl.SET_VERTEX_BUFFERS, 0, [16, 0, rt + 1]) +
                     gl.shader(6, 0, gl.VS) + cmd(gl.BIND_SHADER, 0, [6, 0]) +
                     gl.shader(7, 1, 'FRAG\nPROPERTY FS_COLOR0_WRITES_ALL_CBUFS 1\nDCL OUT[0], COLOR\nDCL SAMP[0]\nDCL SVIEW[0], 2D, FLOAT\nDCL TEMP[0]\n'
                                     'IMM[0] FLT32 {0.5, 0.5, 0.0, 0.0}\n  0: TEX TEMP[0], IMM[0], SAMP[0], 2D\n  1: MOV OUT[0], TEMP[0]\n  2: END\n') +
                     cmd(gl.BIND_SHADER, 0, [7, 1]))
            assert gl.submit(conn, setup) == 0

        def sample(conn, ident):
            """Creates the texture's view and draws with it."""
            assert gl.submit(conn, cmd(CREATE_OBJECT, VIEW, [ident, ident, 67 | 2 << 24, 0, 0, 0x688]) + cmd(SET_SAMPLER_VIEWS, 0, [1, 0, ident]) +
                             cmd(gl.DRAW_VBO, 0, [0, 4, 5, 0, 1, 0, 0, 0, 0, 0, 3, 0])) == 0

        def forget(conn, ident):
            return gl.submit(conn, cmd(SET_SAMPLER_VIEWS, 0, [1, 0, 0]) + cmd(DESTROY_OBJECT, VIEW, [ident]))

        assert create(anchor, 912, 5) == 0
        busy.send(ATTACH_GLOBAL, [912])
        assert busy.recv(ATTACH_GLOBAL, 1) == (0,)
        sample(busy, 912)
        assert gl.submit(anchor, [RESOURCE_COPY_REGION | 13 << 16, 11, 0, 0, 0, 0, 912, 0, 0, 0, 0, W, H, 1]) == 0
        assert forget(busy, 912) == 0
        assert retire(busy, REF, 912)[0] == DONE and retire(anchor, OWNER, 912)[0] == DONE
        seconds = released(912, 5)
        gp.check('a texture on an idle context\'s barrier list comes back', seconds is not None, 'after %s s' % seconds)
        for conn, ident in ((anchor, 11), (busy, 12)):
            sample(conn, ident)
            assert forget(conn, ident) == 0
        gp.check('both contexts draw on', server.poll() is None)

        cmd, index, vertex, storage, image = gl.cmd, 1 << 5, 1 << 4, 1 << 14, 1 << 15
        layout = lambda n: cmd(gl.BIND_OBJECT, gl.OBJ_VERTEX_ELEMENTS, [n])
        set_index = lambda n: cmd(SET_INDEX_BUFFER, 0, [n, 2, 0] if n else [0])
        set_vertex = lambda n: cmd(gl.SET_VERTEX_BUFFERS, 0, [16, 0, n])
        program = lambda n: cmd(gl.BIND_SHADER, 0, [n, 1])
        set_storage = lambda n: cmd(SET_SHADER_BUFFERS, 0, [1, 0, 0, 96 << 10 if n else 0, n])
        set_image = lambda n: cmd(SET_SHADER_IMAGES, 0, [1, 0, 67 if n else 0, 3, 0, 96 << 10 if n else 0, n])
        draw, draw_indexed = (cmd(gl.DRAW_VBO, 0, [0, 4, LAYOUT, indexed, 1, 0, 0, 0, 0, 0, 3, 0]) for indexed in (0, 1))

        # each case makes a buffer through `anchor`, uses it in `busy`, frees it in both, and leaves every context idle
        assert gl.submit(busy, cmd(gl.CREATE_OBJECT, gl.OBJ_VERTEX_ELEMENTS, [LAYOUT + 72, 0, 0, 0, gl.FORMAT_R32G32B32A32_FLOAT]) +
                         gl.shader(9, 1, 'FRAG\nPROPERTY FS_COLOR0_WRITES_ALL_CBUFS 1\nDCL OUT[0], COLOR\nDCL BUFFER[0]\nIMM[0] UINT32 {0, 7, 0, 0}\n'
                                         'IMM[1] FLT32 {0.0, 1.0, 0.0, 1.0}\n  0: STORE BUFFER[0].x, IMM[0].xxxx, IMM[0].yyyy\n  1: MOV OUT[0], IMM[1]\n'
                                         '  2: END\n')) == 0
        cases = (
            ('never used', index, lambda n: draw),
            ('index: drawn with, cleared, draws on', index, lambda n: set_index(n) + draw_indexed + set_index(0) + draw),
            ('index: drawn with, cleared, another layout', index, lambda n: set_index(n) + draw_indexed + set_index(0) + layout(LAYOUT + 72) + draw),
            ('index: drawn with, cleared', index, lambda n: set_index(n) + draw_indexed + set_index(0)),
            ('index: drawn with last', index, lambda n: set_index(n) + draw_indexed),
            ('vertex: drawn with, replaced, draws on', vertex, lambda n: set_vertex(n) + draw + set_vertex(VERTICES) + draw),
            ('vertex: drawn with, replaced, another layout', vertex, lambda n: set_vertex(n) + draw + set_vertex(VERTICES) + layout(LAYOUT + 72) + draw),
            ('vertex: drawn with, replaced', vertex, lambda n: set_vertex(n) + draw + set_vertex(VERTICES)),
            ('vertex: drawn with last', vertex, lambda n: set_vertex(n) + draw),
            ('storage: written by the last draw', storage, lambda n: program(9) + set_storage(n) + draw),
            ('storage: written, cleared', storage, lambda n: program(9) + set_storage(n) + draw + set_storage(0)),
            ('image: set last', image, lambda n: set_image(n) + draw))
        for i, (name, bind, words) in enumerate(cases):
            ident, args = 960 + i, [0, 64, bind, 1 << 20 if bind == index else 96 << 10, 1, 1, 1, 0, 0, 0]
            for _ in range(4):                                             # the size settles once the driver has seen the kind
                pool.send(gp.SIZE_3D, [0] + args)
                lo = pool.recv(gp.SIZE_3D, 4)[1]
            # memory of its own for each: one that is kept must not fail the next
            assert gp.run_chunks(anchor, gp.CREATE_STORAGE, [ident] + args, [((1088 + 2 * i) * MIB, lo + 0xffff & ~0xffff)])[-1][0] == 0, name
            busy.send(ATTACH_GLOBAL, [ident])
            assert busy.recv(ATTACH_GLOBAL, 1) == (0,)
            assert gl.submit(busy, words(ident)) == 0, name
            assert retire(busy, REF, ident)[0] == DONE and retire(anchor, OWNER, ident)[0] == DONE
            seconds = released(ident, 5)
            gp.check('a freed buffer comes back: ' + name, seconds is not None, 'after %s s' % seconds)
            assert gl.submit(busy, set_index(0) + set_vertex(VERTICES) + set_storage(0) + set_image(0) + program(7) + layout(LAYOUT) + draw) == 0
        gp.check('the server draws on after the buffers', server.poll() is None)
    finally:
        server.terminate()
        try:
            server.wait(10)
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait()
        if gp.failures or sys.exc_info()[0]:
            log.seek(0)
            print(log.read()[-3000:], file=sys.stderr)
        shutil.rmtree(tmp)
    if gp.failures:
        print('FAILED:', ' '.join(gp.failures))
        return 1
    print('vtest-storage-proof: PASS')
    return 0


if __name__ == '__main__':
    if len(sys.argv) != 5:
        raise SystemExit(__doc__)
    sys.exit(main())
