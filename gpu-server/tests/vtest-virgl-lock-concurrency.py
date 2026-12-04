#!/usr/bin/env python3
"""Native Zink/virgl fence concurrency regression.

Build gpud-host with -DPS5WL_GPUD_HOST3D=1 and
-DPS5WL_GPUD_TEST_SLOW_GL_FENCE=1, then run:
python3 gpu-server/tests/vtest-virgl-lock-concurrency.py build/gpud/host/gpud-host
The first fence of one context is held unready for two seconds.
A different context must create and unref a real HOST3D GL blob and retire
its own fence during that interval. Later fences on the slow timeline must
stay ordered, even while a third context closes.
Independent GL buffer work and a fence also pass a delayed context create.
A native-ready fence without queries can publish during held resource work.
Only the reserved generation waits during native resource preparation.
An unrelated framebuffer clear and readback pass a held GLSL translation.
Independent drawing also passes readback; attach of that backing waits.
"""
import array
from concurrent.futures import ThreadPoolExecutor
import errno
import os
from pathlib import Path
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
FENCE_WAIT_MARKER = 'synthetic guest GL fence wait begin'
ATTACH_GLOBAL, CREATE_GLOBAL = 0x101, 0x102


def send(sock, command, words=()):
    sock.sendall(struct.pack('=II', len(words), command) +
                 struct.pack(f'={len(words)}I', *words))


def receive(sock, command, count):
    data = bytearray()
    while len(data) < (count + 2) * 4:
        part = sock.recv((count + 2) * 4 - len(data))
        if not part:
            raise RuntimeError(f'gpud closed before response to {command}')
        data.extend(part)
    result = struct.unpack(f'={count + 2}I', data)
    if result[:2] != (count, command):
        raise RuntimeError(f'unexpected vtest response: {result}')
    return result[2:]


def context(path, name, *, await_create=True):
    sock = socket.socket(socket.AF_UNIX)
    sock.settimeout(6)
    try:
        sock.connect(str(path))
        label = name.encode() + b'\0'
        sock.sendall(struct.pack('=II', len(label), 8) + label)
        send(sock, 11, [4])
        if receive(sock, 11, 1) != (4,):
            raise RuntimeError('vtest protocol mismatch')
        send(sock, 17, [2])  # Real vrend context with HOST3D capset.
        send(sock, 10)
        if await_create:
            receive(sock, 10, 0)  # Orders context creation on this connection.
        return sock
    except BaseException:
        sock.close()
        raise


def receive_fd(sock):
    data, anc, flags, _ = sock.recvmsg(1, socket.CMSG_SPACE(4))
    if data != b'\0' or flags or len(anc) != 1 or anc[0][:2] != (socket.SOL_SOCKET, socket.SCM_RIGHTS):
        raise RuntimeError('invalid descriptor transfer')
    fds = array.array('i')
    fds.frombytes(anc[0][2])
    if len(fds) != 1:
        raise RuntimeError('invalid descriptor count')
    return fds[0]


def resource_args(ident):
    # PIPE_BUFFER, R8_UNORM, VERTEX_BUFFER.
    return [ident, 0, 64, 16, 64, 1, 1, 1, 0, 0, 0]


def submit_timeline_point(sock, words=(0,)):
    send(sock, 19, [0, 0])
    ident, = receive(sock, 19, 1)
    send(sock, 24, [1, 1, 9, len(words), 9 + len(words), 1, 0, 0, 0, *words, ident, 1, 0])
    send(sock, 10)
    receive(sock, 10, 0)  # Fence was submitted, not necessarily retired.
    return ident


def submit_vertex_shader(sock):
    text = b'VERT\nDCL IN[0]\nDCL OUT[0], POSITION\nMOV OUT[0], IN[0]\nEND\n\x00'
    packed = text + b'\0' * (-len(text) % 4)
    words = struct.unpack(f'={len(packed) // 4}I', packed)
    # CREATE_OBJECT(shader) with vertex stage, byte length and no streamout.
    send(sock, 6, [1 | (4 << 8) | ((5 + len(words)) << 16),
                   1, 0, len(text), 64, 0, *words])
    send(sock, 10)


def clear_red_frame(sock, target):
    # 16x16 RGBA8 2D render target, followed by its surface and framebuffer.
    send(sock, CREATE_GLOBAL, [target, 2, 67, 2, 16, 16, 1, 1, 0, 0, 0])
    if receive(sock, CREATE_GLOBAL, 1) != (0,):
        raise RuntimeError('could not allocate the unrelated context framebuffer')
    return submit_timeline_point(sock, [
        1 | (8 << 8) | (5 << 16), target, target, 67, 0, 0,
        5 | (3 << 16), 1, 0, target,
        7 | (8 << 16), 1 << 2, 0x3f800000, 0, 0, 0x3f800000, 0, 0, 0,
    ])


def request_red_frame(sock, target):
    # TRANSFER_GET: resource, level, stride/layer_stride, box, byte count.
    send(sock, 4, [target, 0, 64, 0, 0, 0, 0, 16, 16, 1, 1024])


def receive_red_frame(sock):
    with sock.makefile('rb', buffering=0) as stream:
        data = bytearray()
        while len(data) < 1024:
            pixels = stream.read(1024 - len(data))
            if not pixels:
                raise RuntimeError('frame readback stopped before 1024 bytes')
            data.extend(pixels)
    if data != b'\xff\x00\x00\xff' * 256:
        raise RuntimeError('framebuffer clear produced the wrong pixels')


def read_red_frame(sock, target):
    request_red_frame(sock, target)
    receive_red_frame(sock)


def timeline_wait_fd(sock, ident):
    send(sock, 23, [0, 5000, ident, 1, 0])
    receive(sock, 23, 0)
    return receive_fd(sock)


def create_blob(sock, ident):
    # virgl_protocol.h: PIPE_RESOURCE_CREATE, PIPE_BUFFER, R8_UNORM,
    # VERTEX_BUFFER, PERSISTENT|COHERENT GL buffer storage.
    send(sock, 6, [48 | (11 << 16), 0, 64, 16, 4096, 1, 1, 1, 0, 0, 6, 0])
    send(sock, 0x109)
    status, = receive(sock, 0x109, 1)
    if status:
        raise RuntimeError(f'pending GL buffer creation failed: {status}')
    send(sock, 18, [2, 1, 4096, 0, 0, 0, ident])
    resource, = receive(sock, 18, 1)
    if resource != ident:
        raise RuntimeError(f'HOST3D blob creation failed: {resource}')
    fd = receive_fd(sock)
    try:
        if os.fstat(fd).st_size != 16384:  # GPUD exposes whole 16 KiB pinning granules.
            raise RuntimeError('HOST3D backing size does not match pinning granularity')
    finally:
        os.close(fd)
    send(sock, 3, [ident])
    send(sock, 10)
    receive(sock, 10, 0)  # Orders RESOURCE_UNREF.

def wait_for_marker(log, process, marker=FENCE_WAIT_MARKER):
    deadline = time.monotonic() + 6
    while time.monotonic() < deadline:
        if marker in log.read_text(errors='replace'):
            return
        if process.poll() is not None:
            raise RuntimeError(f'gpud exited before reaching {marker!r}')
        time.sleep(.01)  # Startup/fixture synchronization, not a GPU busy-spin.
    raise RuntimeError(f'{marker!r} not reached; build with -DPS5WL_GPUD_TEST_SLOW_GL_FENCE=1')


def main(executable):
    with tempfile.TemporaryDirectory(prefix='virgl-lock-concurrency-', dir=ROOT / 'build') as scratch:
        work = Path(scratch)
        log = work / 'gpud.log'
        env = dict(os.environ)
        env['PS5WL_GPUD_TEST_VIRGL'] = '1'
        env['GALLIUM_DRIVER'] = 'zink'
        # Only this native stand-in runs LVP; Mesa Zink excludes CPU Vulkan
        # devices unless the host test explicitly opts into software rendering.
        env['LIBGL_ALWAYS_SOFTWARE'] = 'true'
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        with log.open('w') as output:
            server = subprocess.Popen([str(executable), str(work / 'vtest'), str(work / 'render')],
                                      env=env, stdout=output, stderr=output)
            try:
                for _ in range(200):
                    if (work / 'vtest').exists():
                        break
                    if server.poll() is not None:
                        raise RuntimeError('gpud exited during startup')
                    time.sleep(.05)
                else:
                    raise RuntimeError('vtest did not start')
                with context(work / 'vtest', 'slow-fence-ctx10') as slow, \
                     context(work / 'vtest', 'independent-resource-ctx2') as other:
                    # Warm the native GL buffer path before timing the second
                    # context, so this measures contention rather than startup.
                    create_blob(other, 9000)
                    send(other, 0x109)
                    if receive(other, 0x109, 1) != (0,):
                        raise RuntimeError('virgl status query did not answer and keep its socket')
                    send(other, 0x109, [123])  # Malformed request is per-command.
                    if receive(other, 0x109, 1) != (errno.EPROTO,):
                        raise RuntimeError('malformed status query closed virgl socket')
                    send(other, 0x109)
                    if receive(other, 0x109, 1) != (0,):
                        raise RuntimeError('virgl socket was not usable after a bad status query')
                    with os.fdopen(timeline_wait_fd(slow, submit_timeline_point(slow)), 'rb', buffering=0) as head:
                        wait_for_marker(log, server)
                        if select.select([head], [], [], 0)[0]:
                            raise RuntimeError('timeline retired before the synthetic fence wait')
                        with context(work / 'vtest', 'unrelated-close') as closing:
                            closing.shutdown(socket.SHUT_WR)
                            if closing.recv(1) != b'':
                                raise RuntimeError('unexpected reply while closing a context')
                        start = time.monotonic()
                        create_blob(other, 9001)
                        elapsed = time.monotonic() - start
                        if elapsed >= 1:
                            raise RuntimeError(f'unrelated CREATE_BLOB/UNREF waited {elapsed:.3f}s on the 2s GPU fence')
                        with os.fdopen(timeline_wait_fd(slow, submit_timeline_point(slow)), 'rb', buffering=0) as later, \
                             os.fdopen(timeline_wait_fd(other, submit_timeline_point(other)), 'rb', buffering=0) as independent:
                            if not select.select([independent], [], [], 1)[0] or independent.read(1) != b'\x01':
                                raise RuntimeError('independent fence waited behind an unrelated native head')
                            if select.select([head, later], [], [], 0)[0]:
                                raise RuntimeError('a fence overtook the held head on its native timeline')
                            if not select.select([later], [], [], 6)[0] or later.read(1) != b'\x01':
                                raise RuntimeError('later fence never retired after the held head')
                            if not select.select([head], [], [], 0)[0] or head.read(1) != b'\x01':
                                raise RuntimeError('later point retired without publishing its predecessor')
                        print(f'PASS unrelated fence and CREATE_BLOB/UNREF={elapsed:.3f}s; slow timeline stayed ordered')
                    with context(work / 'vtest', 'slow-native-context-create', await_create=False) as delayed:
                        wait_for_marker(log, server, 'synthetic guest GL context create begin')
                        create_blob(other, 9002)
                        target = 9010
                        with os.fdopen(timeline_wait_fd(other, clear_red_frame(other, target)), 'rb', buffering=0) as independent:
                            if not select.select([independent], [], [], 1)[0] or independent.read(1) != b'\x01':
                                raise RuntimeError('independent timeline stalled during native context creation')
                        read_red_frame(other, target)
                        if select.select([delayed], [], [], 0)[0]:
                            raise RuntimeError('native context create completed before the unrelated GL work')
                        receive(delayed, 10, 0)
                        print('PASS independent GL create, clear, fence and readback during native context creation')
                    with context(work / 'vtest', 'slow-native-context-destroy') as closing:
                        closing.shutdown(socket.SHUT_WR)
                        wait_for_marker(log, server, 'synthetic guest GL context destroy begin')
                        target = 9014
                        with os.fdopen(timeline_wait_fd(other, clear_red_frame(other, target)), 'rb', buffering=0) as independent:
                            if not select.select([independent], [], [], 1)[0] or independent.read(1) != b'\x01':
                                raise RuntimeError('independent timeline stalled during native context destruction')
                        read_red_frame(other, target)
                        if select.select([closing], [], [], 0)[0]:
                            raise RuntimeError('closing context reported EOF before unrelated rendering')
                        if closing.recv(1) != b'':
                            raise RuntimeError('closing context sent unexpected data')
                        print('PASS independent GL render and fence during native context destruction')
                    with context(work / 'vtest', 'slow-native-shader-translate') as compiling:
                        submit_vertex_shader(compiling)
                        wait_for_marker(log, server, 'synthetic guest GLSL translation begin')
                        target = 9011
                        with os.fdopen(timeline_wait_fd(other, clear_red_frame(other, target)), 'rb', buffering=0) as independent:
                            if not select.select([independent], [], [], 1)[0] or independent.read(1) != b'\x01':
                                raise RuntimeError('independent rendering stalled during GLSL translation')
                        read_red_frame(other, target)
                        if select.select([compiling], [], [], 0)[0]:
                            raise RuntimeError('GLSL translation completed before unrelated rendering')
                        receive(compiling, 10, 0)
                        print('PASS independent GL clear, fence and readback during GLSL translation')
                    with context(work / 'vtest', 'slow-native-private-readback') as reading, \
                         context(work / 'vtest', 'same-attachment-waits-for-readback') as joining:
                        target = 9012
                        with os.fdopen(timeline_wait_fd(reading, clear_red_frame(reading, target)), 'rb', buffering=0) as drawn:
                            if not select.select([drawn], [], [], 5)[0] or drawn.read(1) != b'\x01':
                                raise RuntimeError('frame for readback did not finish drawing')
                        request_red_frame(reading, target)
                        wait_for_marker(log, server, 'synthetic guest private readback begin')
                        send(joining, ATTACH_GLOBAL, [target])
                        with os.fdopen(timeline_wait_fd(other, clear_red_frame(other, 9013)), 'rb', buffering=0) as independent:
                            if not select.select([independent], [], [], 1)[0] or independent.read(1) != b'\x01':
                                raise RuntimeError('unrelated rendering waited for a private readback')
                        read_red_frame(other, 9013)
                        if select.select([reading, joining], [], [], 0)[0]:
                            raise RuntimeError('readback finished or attachment overtook the held transfer')
                        receive_red_frame(reading)
                        if receive(joining, ATTACH_GLOBAL, 1) != (0,):
                            raise RuntimeError('attachment did not resume after readback')
                        read_red_frame(joining, target)
                        print('PASS unrelated render during readback; same-resource attach saw the exact bytes')
                    with context(work / 'vtest', 'slow-fence-ctx10') as retiring, \
                         context(work / 'vtest', 'slow-virgl-resource-envelope') as blocked, \
                         ThreadPoolExecutor(max_workers=1) as pool:
                        with os.fdopen(timeline_wait_fd(retiring, submit_timeline_point(retiring)), 'rb', buffering=0) as point:
                            job = pool.submit(create_blob, blocked, 9003)
                            wait_for_marker(log, server, 'synthetic VirGL resource envelope held')
                            if not select.select([point], [], [], 3)[0] or point.read(1) != b'\x01':
                                raise RuntimeError('query-free fence publication waited for the resource envelope')
                            if job.done():
                                raise RuntimeError('resource envelope was not held at publication')
                        job.result(timeout=6)
                        print('PASS native-ready fence published while unrelated resource work held the envelope')
                    with context(work / 'vtest', 'slow-unpublished-resource-create') as creating:
                        ident = 9004
                        send(creating, CREATE_GLOBAL, resource_args(ident))
                        wait_for_marker(log, server, 'synthetic VirGL resource reservation held')
                        send(other, CREATE_GLOBAL, resource_args(ident))
                        if receive(other, CREATE_GLOBAL, 1) != (errno.EEXIST,):
                            raise RuntimeError('a second create displaced an unpublished generation')
                        send(other, ATTACH_GLOBAL, [ident])
                        if receive(other, ATTACH_GLOBAL, 1) != (errno.EBUSY,):
                            raise RuntimeError('an attach observed an unpublished generation')
                        send(other, CREATE_GLOBAL, resource_args(ident + 1))
                        if receive(other, CREATE_GLOBAL, 1) != (0,):
                            raise RuntimeError('unrelated resource did not allocate during the reservation')
                        if select.select([creating], [], [], 0)[0]:
                            raise RuntimeError('unrelated allocation did not overtake the held reservation')
                        if receive(creating, CREATE_GLOBAL, 1) != (0,):
                            raise RuntimeError('reserved resource did not publish')
                        send(other, ATTACH_GLOBAL, [ident])
                        if receive(other, ATTACH_GLOBAL, 1) != (0,):
                            raise RuntimeError('published generation could not be attached')
                        print('PASS unrelated allocation and same-ID exclusion during resource preparation')
                    with context(work / 'vtest', 'slow-native-resource-release') as owner:
                        ident = 9006
                        send(owner, CREATE_GLOBAL, resource_args(ident))
                        if receive(owner, CREATE_GLOBAL, 1) != (0,):
                            raise RuntimeError('could not allocate the resource to retire')
                        send(owner, 3, [ident])
                        send(owner, 10)
                        wait_for_marker(log, server, 'synthetic VirGL detached native storage held')
                        send(other, CREATE_GLOBAL, resource_args(ident))
                        if receive(other, CREATE_GLOBAL, 1) != (errno.EEXIST,):
                            raise RuntimeError('detached generation was reused before native release')
                        send(other, CREATE_GLOBAL, resource_args(ident + 1))
                        if receive(other, CREATE_GLOBAL, 1) != (0,):
                            raise RuntimeError('unrelated allocation was blocked by detached storage')
                        if select.select([owner], [], [], 0)[0]:
                            raise RuntimeError('native release completed before the independent allocation')
                        receive(owner, 10, 0)
                        send(other, CREATE_GLOBAL, resource_args(ident))
                        if receive(other, CREATE_GLOBAL, 1) != (0,):
                            raise RuntimeError('the retired ID remained reserved after native release')
                        print('PASS unrelated allocation and ordered ID reuse during native teardown')
            except BaseException:
                print(log.read_text(errors='replace')[-8000:], file=sys.stderr)
                raise
            finally:
                server.terminate()
                try:
                    server.wait(10)
                except subprocess.TimeoutExpired:
                    server.kill()
                    server.wait()


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    main(Path(sys.argv[1]).resolve())
