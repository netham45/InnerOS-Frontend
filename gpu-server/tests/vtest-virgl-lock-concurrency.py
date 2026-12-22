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
A new context's release from its creating thread holds no lock.
A native-ready fence without queries can publish during held resource work.
Only the reserved generation waits during native resource preparation.
An unrelated framebuffer clear and readback pass a held GLSL translation.
Independent drawing also passes readback; attach of that backing waits.
The first deferred fence also survives a second context being prepared while
the owner holds the registry, then publication flushes the deferred prefix.
Fence-only batches with no decoded commands must still retire.
Two contexts with disjoint shared bindings can render concurrently; an
attachment to the dispatch buffer waits for its owning submit.
Dropping an attachment that never acquired a native ref restores overlap.
Separate imported files can overlap. Different VirGL IDs for one file
share its lane, even if a guest binding outlives one of the IDs.
Imported texture typing, refresh and release exclude only the same file.
Native fence submission retains shared writer ordering but not the registry.
A whole-frame clear runs on the framebuffer owner, excluding shared readers.
An unpublished HOST3D pin excludes reuse of its ID, not other rendering.
A retained framebuffer binding reserves its old storage, not a reused wire ID.
A framebuffer clear can overlap while its earlier query is unpublished.
A native texture copy retains both operands while unrelated rendering proceeds.
The fallback shader blitter has its own lane, independent of a regular clear.
Guest subcontext EGL allocation and destruction do not block another owner.
Inline texture upload retains its backing while a different owner renders.
A private HOST3D pin can retire on a helper only after owner idle proof.
An unfenced batch gets its real retirement marker on the proof owner's lane.
A shared backing proof borrows its producer, not an unrelated renderer.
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
IMPORT_RESOURCE = 0x100
DISPATCH = [37 | (8 << 16), 1, 1, 1, 1, 1, 1, 0, 0,
            36 | (1 << 16), (1 << 14) - 1]  # LAUNCH_GRID, MEMORY_BARRIER

RED = b'\xff\x00\x00\xff'
GREEN = b'\x00\xff\x00\xff'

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


def import_shm(sock, ident, fd):
    send(sock, IMPORT_RESOURCE, [ident, 4096, 0, 0])
    sock.sendmsg([b'\0'], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array('i', [fd]))])
    if receive(sock, IMPORT_RESOURCE, 1) != (0,):
        raise RuntimeError('could not import real shared memory')


def wait_timeline_point(sock, ident):
    with os.fdopen(timeline_wait_fd(sock, ident), 'rb', buffering=0) as ready:
        if not select.select([ready], [], [], 5)[0] or ready.read(1) != b'\x01':
            raise RuntimeError('timeline point did not retire')


def linear_import_type(ident):
    # PIPE_RESOURCE_SET_TYPE: one linear 16x16 RGBA8 plane, stride 64.
    return [49 | (10 << 16), ident, 67, 2, 16, 16, 0, 0, 0, 64, 0]


def check_retained_import(compute, peer, ident, other, log, server):
    # The surface retains the typed texture after the ID is withdrawn.
    wait_timeline_point(peer, submit_timeline_point(peer, [
        *linear_import_type(ident), *bind_framebuffer(ident),
    ]))
    send(peer, 3, [ident])
    send(peer, 10)
    receive(peer, 10, 0)

    marker = 'synthetic guest native framebuffer clear begin'
    count = log.read_text().count(marker) + 1
    with ThreadPoolExecutor(max_workers=1) as pool:
        job = pool.submit(submit_timeline_point, peer, clear_words(0x3f800000, 0))
        wait_for_marker(log, server, marker, count=count)
        send(compute, 6, [0])  # Another ID for the same file is still attached.
        send(compute, 10)
        wait_timeline_point(other, clear_red_frame(other, 9031))
        read_red_frame(other, 9031)
        if job.done() or select.select([compute], [], [], 0)[0]:
            raise RuntimeError('an aliased submit did not respect the detached binding')
        wait_timeline_point(peer, job.result(timeout=5))
        receive(compute, 10, 0)
    # Drop both the native framebuffer reference and its surface object.
    send(peer, 6, [5 | (2 << 16), 0, 0, 3 | (8 << 8) | (1 << 16), ident])
    send(peer, 10)
    receive(peer, 10, 0)
    print('PASS retained import excludes its file aliases but not unrelated rendering')


def check_import_refresh(path, log, server, other):
    marker = 'synthetic guest Venus upload begin'
    with context(path, 'slow-native-venus-upload') as copying, \
         context(path, 'alias-of-uploading-image') as peer, \
         tempfile.TemporaryFile(dir=path.parent) as backing, \
         ThreadPoolExecutor(max_workers=1) as pool:
        src, dst = 0x80000010, 9020
        fd = backing.fileno()
        os.ftruncate(fd, 4096)
        if os.pwrite(fd, RED * 256, 0) != 1024:
            raise RuntimeError('short import fixture write')
        import_shm(copying, src, fd)
        import_shm(peer, 0x80000011, fd)
        send(copying, CREATE_GLOBAL, [dst, 2, 67, 2, 16, 16, 1, 1, 0, 0, 0])
        if receive(copying, CREATE_GLOBAL, 1) != (0,):
            raise RuntimeError('could not allocate the import copy destination')
        job = pool.submit(submit_timeline_point, copying, linear_import_type(src))
        wait_for_marker(log, server, 'synthetic guest Venus texture allocation begin')
        send(peer, ATTACH_GLOBAL, [src])
        wait_timeline_point(other, clear_red_frame(other, 9028))
        read_red_frame(other, 9028)
        if job.done() or select.select([peer], [], [], 0)[0]:
            raise RuntimeError('another connection observed an incompletely typed texture')
        wait_timeline_point(copying, job.result(timeout=5))
        if receive(peer, ATTACH_GLOBAL, 1) != (0,):
            raise RuntimeError('typed texture attachment did not resume after allocation')
        print('PASS unrelated rendering during SHM typing; same backing waits for publication')
        copy = [17 | (13 << 16), dst, 0, 0, 0, 0, src, 0, 0, 0, 0, 16, 16, 1]
        job = pool.submit(submit_timeline_point, copying, [*copy, *copy])
        wait_for_marker(log, server, marker)
        send(peer, 6, [0])
        send(peer, 10)
        wait_timeline_point(other, clear_red_frame(other, 9021))
        read_red_frame(other, 9021)
        if job.done() or select.select([peer], [], [], 0)[0]:
            raise RuntimeError('an aliased submit passed the held upload')
        wait_timeline_point(copying, job.result(timeout=5))
        receive(peer, 10, 0)
        read_red_frame(copying, dst)
        if log.read_text().count(marker) != 1:
            raise RuntimeError('the same submit refreshed its import more than once')
        if os.pwrite(fd, GREEN * 256, 0) != 1024:
            raise RuntimeError('short import refresh fixture write')
        wait_timeline_point(copying, submit_timeline_point(copying, copy))
        request_red_frame(copying, dst)
        receive_frame(copying, GREEN)
        if log.read_text().count(marker) != 2:
            raise RuntimeError('a later submit did not re-read the import')
    print('PASS import refresh overlaps unrelated rendering and preserves both exact frames')


def check_import_release(path, log, server, other):
    with context(path, 'slow-native-venus-release') as owner, \
         context(path, 'alias-of-retiring-image') as peer, \
         tempfile.TemporaryFile(dir=path.parent) as backing:
        ident = 0x80000012
        os.ftruncate(backing.fileno(), 4096)
        import_shm(owner, ident, backing.fileno())
        import_shm(peer, ident + 1, backing.fileno())
        wait_timeline_point(owner, submit_timeline_point(owner, linear_import_type(ident)))
        send(owner, 3, [ident])
        send(owner, 10)
        wait_for_marker(log, server, 'synthetic VirGL imported texture release held')
        send(peer, 6, [0])
        send(peer, 10)
        wait_timeline_point(other, clear_red_frame(other, 9038))
        read_red_frame(other, 9038)
        if select.select([owner, peer], [], [], 0)[0]:
            raise RuntimeError('a file alias passed the held import destructor')
        receive(owner, 10, 0)
        receive(peer, 10, 0)
    print('PASS imported native release does not block unrelated rendering')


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


def create_shader(stage, text, handle=1):
    text += b'\0'
    packed = text + b'\0' * (-len(text) % 4)
    words = struct.unpack(f'={len(packed) // 4}I', packed)
    # CREATE_OBJECT(shader) with byte length and no streamout/local memory.
    return [1 | (4 << 8) | ((5 + len(words)) << 16), handle, stage, len(text), 64, 0, *words]


def submit_vertex_shader(sock):
    send(sock, 6, create_shader(0, b'VERT\nDCL IN[0]\nDCL OUT[0], POSITION\nMOV OUT[0], IN[0]\nEND\n'))
    send(sock, 10)


def compute_store_words(sock, target):
    send(sock, CREATE_GLOBAL, [target, 0, 64, 1 << 14, 64, 1, 1, 1, 0, 0, 0])
    if receive(sock, CREATE_GLOBAL, 1) != (0,):
        raise RuntimeError('compute buffer allocation failed')
    shader = create_shader(5, b'''COMP
PROPERTY CS_FIXED_BLOCK_WIDTH 1
PROPERTY CS_FIXED_BLOCK_HEIGHT 1
PROPERTY CS_FIXED_BLOCK_DEPTH 1
DCL BUFFER[0]
IMM[0] UINT32 {0, 16909060, 0, 0}
0: STORE BUFFER[0].x, IMM[0].xxxx, IMM[0].yyyy
1: END
''')
    return [
        *shader,
        31 | (2 << 16), 1, 5,  # BIND_SHADER
        34 | (5 << 16), 5, 0, 0, 64, target,  # SET_SHADER_BUFFERS
        *DISPATCH,
    ]


def check_native_fence_submit(path, log, server, other):
    with context(path, 'slow-native-fence-submit') as writer, \
         context(path, 'fence-shared-reader') as peer, \
         context(path, 'fence-first-attach') as joining, \
         ThreadPoolExecutor(max_workers=1) as pool:
        target = 9022
        words = compute_store_words(writer, target)
        send(peer, ATTACH_GLOBAL, [target])
        if receive(peer, ATTACH_GLOBAL, 1) != (0,):
            raise RuntimeError('could not share buffer before the writer fence')
        job = pool.submit(submit_timeline_point, writer, words)
        wait_for_marker(log, server, 'synthetic guest native fence submit begin')
        send(joining, ATTACH_GLOBAL, [target])
        send(peer, 4, [target, 0, 4, 0, 0, 0, 0, 4, 1, 1, 4])
        with os.fdopen(timeline_wait_fd(other, clear_red_frame(other, 9023)), 'rb', buffering=0) as ready:
            if not select.select([ready], [], [], 1)[0] or ready.read(1) != b'\x01':
                raise RuntimeError('unrelated render waited for native fence submission')
        read_red_frame(other, 9023)
        if job.done() or select.select([peer, joining], [], [], 0)[0]:
            raise RuntimeError('shared access overtook the writer GL flush')
        wait_timeline_point(writer, job.result(timeout=5))
        if receive(joining, ATTACH_GLOBAL, 1) != (0,):
            raise RuntimeError('attachment did not resume after native fence submission')
        with peer.makefile('rb') as stream:
            if stream.read(4) != struct.pack('=I', 16909060):
                raise RuntimeError('fenced shared write did not preserve exact bytes')
    print('PASS unrelated rendering during native fence submission; sharing respected writer flush')


def check_native_proof_fence(path, log, server, other):
    with context(path, 'slow-native-proof-fence') as owner:
        send(owner, 15, [0x10a5])
        if receive(owner, 15, 2) != (1, 1):
            raise RuntimeError('owner retirement proof unavailable')
        send(owner, 6, [0])  # Native command with no guest sync point.
        send(owner, 0x109)
        if receive(owner, 0x109, 1) != (0,):
            raise RuntimeError('could not submit an unfenced native command')

        def close_result():
            request = (4, 0, 1, 0)
            send(owner, 0x110, request)
            result, *echo = receive(owner, 0x110, 5)
            if tuple(echo) != request or result not in (0, 1):
                raise RuntimeError('native owner close proof was refused')
            return result

        marker = 'synthetic guest native fence submit begin'
        count = log.read_text().count(marker)
        if close_result() != 1:
            raise RuntimeError('unfenced command was closed without proof')
        wait_for_marker(log, server, marker, count=count + 1)
        wait_timeline_point(other, clear_red_frame(other, 9056))
        read_red_frame(other, 9056)
        if close_result() != 1:
            raise RuntimeError('unrelated rendering waited for the native proof marker')
        deadline = time.monotonic() + 5
        while close_result():
            if time.monotonic() >= deadline:
                raise RuntimeError('native proof marker did not complete the close')
            time.sleep(.01)
    print('PASS owner proof fence blocks its close, not an unrelated render')


def check_foreign_proof_fence(path, log, server, other):
    with context(path, 'slow-native-proof-fence') as producer, \
         context(path, 'shared-backing-proof') as requester:
        send(requester, 15, [0x10a5])
        if receive(requester, 15, 2) != (1, 1):
            raise RuntimeError('shared backing retirement proof unavailable')
        target = 9057
        words = compute_store_words(producer, target)
        send(requester, ATTACH_GLOBAL, [target])
        if receive(requester, ATTACH_GLOBAL, 1) != (0,):
            raise RuntimeError('could not attach the producer buffer')
        send(producer, 6, words)
        send(producer, 0x109)
        if receive(producer, 0x109, 1) != (0,):
            raise RuntimeError('unfenced producer write failed')

        def backing_result():
            request = (2, target, 1, 0)  # BACKING with an unfenced foreign writer.
            send(requester, 0x110, request)
            result, *echo = receive(requester, 0x110, 5)
            if tuple(echo) != request or result not in (0, 1):
                raise RuntimeError('foreign backing proof refused')
            return result

        marker = 'synthetic guest native fence submit begin'
        count = log.read_text().count(marker)
        if backing_result() != 1:
            raise RuntimeError('foreign writer was not covered by a native point')
        wait_for_marker(log, server, marker, count=count + 1)
        wait_timeline_point(other, clear_red_frame(other, 9058))
        read_red_frame(other, 9058)
        if backing_result() != 1:
            raise RuntimeError('unrelated render waited for a foreign producer marker')
        deadline = time.monotonic() + 5
        while backing_result():
            if time.monotonic() >= deadline:
                raise RuntimeError('foreign writer proof did not complete')
            time.sleep(.01)
        send(requester, 4, [target, 0, 4, 0, 0, 0, 0, 4, 1, 1, 4])
        with requester.makefile('rb') as stream:
            if stream.read(4) != struct.pack('=I', 16909060):
                raise RuntimeError('foreign writer bytes were not visible at backing proof')
    print('PASS a foreign writer marker blocks its backing proof, not unrelated rendering')


def check_first_context_transition(path, log, server):
    with context(path, 'slow-deferred-fence-transition') as first:
        words = compute_store_words(first, 8999)
        points = []
        for _ in range(2):
            send(first, 19, [0, 0])  # SYNC_CREATE
            sync, = receive(first, 19, 1)
            points.append(sync)
        point0 = 18 + len(words)
        with os.fdopen(timeline_wait_fd(first, points[0]), 'rb', buffering=0) as older, \
             os.fdopen(timeline_wait_fd(first, points[1]), 'rb', buffering=0) as newer:
            # The first NOP fence defers while this is the sole context.
            # A new context prepares independently but cannot publish until
            # the owner releases the registry; publication flushes that prefix.
            send(first, 24, [2, 1, 17, 1, point0, 1, 0, 0, 0,
                             1, 18, len(words), point0 + 3, 1, 0, 0, 0,
                             0, *words, points[0], 1, 0, points[1], 1, 0])
            wait_for_marker(log, server, 'synthetic guest deferred first fence publication begin')
            with context(path, 'first-peer', await_create=False) as peer:
                if select.select([peer, older, newer], [], [], .2)[0]:
                    raise RuntimeError('foreign context published while the first owner held the registry')
                receive(peer, 10, 0)
                if not select.select([newer], [], [], 4)[0] or newer.read(1) != b'\x01':
                    raise RuntimeError('a fence did not survive second-context publication')
                if not select.select([older], [], [], 0)[0] or older.read(1) != b'\x01':
                    raise RuntimeError('deferred predecessor fence did not retire')
    print('PASS second-context publication flushed the deferred fence after the owner released the registry')


def check_subcontext_lane(path, log, server, other):
    with context(path, 'slow-native-subcontext') as owner:
        for op, mode, target in ((29, 'create', 9044), (30, 'destroy', 9045)):
            send(owner, 6, [op | (1 << 16), 7])
            send(owner, 10)
            wait_for_marker(log, server, f'synthetic guest GL subcontext {mode} begin')
            wait_timeline_point(other, clear_red_frame(other, target))
            read_red_frame(other, target)
            if select.select([owner], [], [], 0)[0]:
                raise RuntimeError(f'guest subcontext {mode} did not stay on its own lane')
            receive(owner, 10, 0)
            send(owner, 0x109)
            if receive(owner, 0x109, 1) != (0,):
                raise RuntimeError(f'guest subcontext {mode} failed')
            wait_timeline_point(owner, clear_red_frame(owner, target + 2))
            read_red_frame(owner, target + 2)
    print('PASS unrelated rendering during real subcontext create and destroy')


def check_unbound_shared_detach(path, log, server):
    with context(path, 'slow-native-dispatch-after-detach') as writer, \
         context(path, 'unbound-importer') as peer:
        target = 8998
        words = compute_store_words(writer, target)
        send(peer, ATTACH_GLOBAL, [target])
        if receive(peer, ATTACH_GLOBAL, 1) != (0,):
            raise RuntimeError('could not share the unbound buffer')
        send(peer, 6, [0])  # Opaque submit, but no native reference acquired.
        send(peer, 3, [target])
        send(peer, 10)
        receive(peer, 10, 0)
        with os.fdopen(timeline_wait_fd(writer, submit_timeline_point(writer, words)), 'rb', buffering=0) as ready:
            wait_for_marker(log, server, 'synthetic guest slow-native-dispatch-after-detach begin')
            if not select.select([ready], [], [], 4)[0] or ready.read(1) != b'\x01':
                raise RuntimeError('dispatch after unbound detach did not retire')
    print('PASS an unbound detach does not disable the owner’s native span')


def allocate_framebuffer(sock, target):
    # 16x16 RGBA8 2D render target.
    send(sock, CREATE_GLOBAL, [target, 2, 67, 2, 16, 16, 1, 1, 0, 0, 0])
    if receive(sock, CREATE_GLOBAL, 1) != (0,):
        raise RuntimeError('could not allocate the context framebuffer')


def bind_framebuffer(target):
    return [
        1 | (8 << 8) | (5 << 16), target, target, 67, 0, 0,
        5 | (3 << 16), 1, 0, target,
    ]


def clear_words(red, green):
    return [7 | (8 << 16), 1 << 2, red, green, 0, 0x3f800000, 0, 0, 0]


def submit_red_clear(sock, target):
    return submit_timeline_point(sock, [*bind_framebuffer(target), *clear_words(0x3f800000, 0)])


def clear_red_frame(sock, target):
    allocate_framebuffer(sock, target)
    return submit_red_clear(sock, target)


def check_framebuffer_clear(path, log, server, other):
    with context(path, 'slow-native-framebuffer-clear') as writer, \
         context(path, 'clear-shared-reader') as peer, \
         ThreadPoolExecutor(max_workers=1) as pool:
        target = 9024
        allocate_framebuffer(writer, target)
        send(peer, ATTACH_GLOBAL, [target])
        if receive(peer, ATTACH_GLOBAL, 1) != (0,):
            raise RuntimeError('could not share the framebuffer before clear')
        marker = 'synthetic guest native framebuffer clear begin'
        count = log.read_text().count(marker) + 1
        job = pool.submit(submit_red_clear, writer, target)
        wait_for_marker(log, server, marker, count=count)
        request_red_frame(peer, target)
        with os.fdopen(timeline_wait_fd(other, clear_red_frame(other, 9025)), 'rb', buffering=0) as ready:
            if not select.select([ready], [], [], 1)[0] or ready.read(1) != b'\x01':
                raise RuntimeError('unrelated clear waited for a different framebuffer')
        read_red_frame(other, 9025)
        if job.done() or select.select([peer], [], [], 0)[0]:
            raise RuntimeError('shared readback overtook its framebuffer clear')
        wait_timeline_point(writer, job.result(timeout=5))
        receive_frame(peer)
    print('PASS unrelated framebuffer clear overlaps; shared reader sees exact clear pixels')


def check_query_pending_clear(path, log, server, other, query_gate):
    marker = 'synthetic guest native framebuffer clear begin'
    with context(path, 'query-prefix-blocked') as writer, \
         ThreadPoolExecutor(max_workers=1) as pool:
        target, query = 9032, 9033
        allocate_framebuffer(writer, target)
        send(writer, CREATE_GLOBAL, [query, 0, 64, 1 << 17, 16, 1, 1, 1, 0, 0, 0])
        if receive(writer, CREATE_GLOBAL, 1) != (0,):
            raise RuntimeError('could not create pending query result backing')
        words = [*bind_framebuffer(target),
                 1 | (9 << 8) | (4 << 16), query, 0, 0, query,
                 19 | (1 << 16), query, 20 | (1 << 16), query,
                 21 | (2 << 16), query, 1, *clear_words(0x3f800000, 0)]
        count = log.read_text().count(marker) + 1
        job = pool.submit(submit_timeline_point, writer, words)
        wait_for_marker(log, server, marker, count=count)
        wait_timeline_point(other, clear_red_frame(other, 9034))
        read_red_frame(other, 9034)
        if job.done():
            raise RuntimeError('pending-query clear did not overlap unrelated rendering')
        with os.fdopen(timeline_wait_fd(writer, job.result(timeout=5)), 'rb', buffering=0) as ready:
            if select.select([ready], [], [], 0)[0]:
                raise RuntimeError('a clear published its covering fence before the query')
            query_gate.write(b'\x01')
            if not select.select([ready], [], [], 5)[0] or ready.read(1) != b'\x01':
                raise RuntimeError('covering fence failed to retire after query release')
        send(writer, 4, [query, 0, 16, 0, 0, 0, 0, 16, 1, 1, 16])
        with writer.makefile('rb') as stream:
            if struct.unpack('=IIQ', stream.read(16))[0] != 1:
                raise RuntimeError('covering fence retired without the finished query result')
    print('PASS owner clear overlaps with a pending query without retiring its fence early')


def check_shared_copy(path, log, server, other):
    with context(path, 'slow-native-texture-copy') as writer, \
         context(path, 'shared-copy-reader') as peer, \
         ThreadPoolExecutor(max_workers=1) as pool:
        src, dst = 9035, 9036
        wait_timeline_point(writer, clear_red_frame(writer, src))
        allocate_framebuffer(writer, dst)
        send(peer, ATTACH_GLOBAL, [dst])
        if receive(peer, ATTACH_GLOBAL, 1) != (0,):
            raise RuntimeError('could not share the copy destination')
        words = [17 | (13 << 16), dst, 0, 0, 0, 0, src, 0, 0, 0, 0, 16, 16, 1]
        job = pool.submit(submit_timeline_point, writer, words)
        wait_for_marker(log, server, 'synthetic guest native texture copy begin')
        request_red_frame(peer, dst)
        wait_timeline_point(other, clear_red_frame(other, 9037))
        read_red_frame(other, 9037)
        if job.done() or select.select([peer], [], [], 0)[0]:
            raise RuntimeError('the destination was readable before the copy')
        wait_timeline_point(writer, job.result(timeout=5))
        receive_frame(peer)
    print('PASS held native texture copy excludes its reader but not unrelated rendering')


def check_inline_upload(path, log, server, other):
    with context(path, 'slow-native-inline-upload') as writer, \
         context(path, 'shared-inline-reader') as peer, \
         ThreadPoolExecutor(max_workers=1) as pool:
        target = 9050
        wait_timeline_point(writer, clear_red_frame(writer, target))
        send(peer, ATTACH_GLOBAL, [target])
        if receive(peer, ATTACH_GLOBAL, 1) != (0,):
            raise RuntimeError('could not share the inline upload destination')
        pixels = struct.unpack('=256I', GREEN * 256)
        words = [9 | ((11 + len(pixels)) << 16), target, 0, 0, 64, 1024,
                 0, 0, 0, 16, 16, 1, *pixels]
        job = pool.submit(submit_timeline_point, writer, words)
        wait_for_marker(log, server, 'synthetic guest native inline upload begin')
        request_red_frame(peer, target)
        wait_timeline_point(other, clear_red_frame(other, 9051))
        read_red_frame(other, 9051)
        if job.done() or select.select([peer], [], [], 0)[0]:
            raise RuntimeError('shared texture was readable before inline upload')
        wait_timeline_point(writer, job.result(timeout=5))
        receive_frame(peer, GREEN)
    print('PASS native inline upload excludes only its shared backing and publishes exact bytes')


def check_blitter_lane(path, log, server, other):
    # RGBA8 -> RGBX8 with linear filtering forces the shader blitter.
    def prepare_blit(sock, src, dst):
        wait_timeline_point(sock, clear_red_frame(sock, src))
        send(sock, CREATE_GLOBAL, [dst, 2, 134, 2, 16, 16, 1, 1, 0, 0, 0])
        if receive(sock, CREATE_GLOBAL, 1) != (0,):
            raise RuntimeError('could not allocate a shader-blit target')
        return [16 | (21 << 16), 0xf | (1 << 8), 0, 0,
                dst, 0, 134, 0, 0, 0, 16, 16, 1, src, 0, 67, 0, 0, 0, 16, 16, 1]

    with context(path, 'slow-native-shader-blit') as writer, \
         context(path, 'second-shader-blit') as blitting, \
         context(path, 'shared-blit-reader') as reader, \
         ThreadPoolExecutor(max_workers=2) as pool:
        first = prepare_blit(writer, 9039, 9040)
        second = prepare_blit(blitting, 9041, 9042)
        send(reader, ATTACH_GLOBAL, [9040])
        if receive(reader, ATTACH_GLOBAL, 1) != (0,):
            raise RuntimeError('could not share the shader-blit target')
        job = pool.submit(submit_timeline_point, writer, first)
        wait_for_marker(log, server, 'synthetic guest native shader blit begin')
        following = pool.submit(submit_timeline_point, blitting, second)
        request_red_frame(reader, 9040)
        wait_timeline_point(other, clear_red_frame(other, 9043))
        read_red_frame(other, 9043)
        if job.done() or following.done() or select.select([reader], [], [], 0)[0]:
            raise RuntimeError('the blitter lane or the shared destination admitted another owner')
        wait_timeline_point(writer, job.result(timeout=5))
        receive_frame(reader)
        wait_timeline_point(blitting, following.result(timeout=5))
        read_red_frame(blitting, 9042)
    print('PASS fallback blits serialize only on their own lane, not regular rendering')


def check_retained_framebuffer(path, log, server, other):
    marker = 'synthetic guest native framebuffer clear begin'
    red = clear_words(0x3f800000, 0)
    with context(path, 'slow-native-framebuffer-clear') as writer, \
         context(path, 'retained-clear-reader') as peer, \
         ThreadPoolExecutor(max_workers=1) as pool:
        target = 9029
        allocate_framebuffer(writer, target)
        send(peer, ATTACH_GLOBAL, [target])
        if receive(peer, ATTACH_GLOBAL, 1) != (0,):
            raise RuntimeError('could not attach reader for inherited framebuffer')
        wait_timeline_point(writer, submit_timeline_point(writer, bind_framebuffer(target)))
        # Neither UNREF tears down the surface installed in the GL state.
        # Reattach and detach once to exercise reusing a retained edge.
        for cycle in range(2):
            if cycle:
                send(writer, ATTACH_GLOBAL, [target])
                if receive(writer, ATTACH_GLOBAL, 1) != (0,):
                    raise RuntimeError('could not reattach the retained framebuffer')
            send(writer, 3, [target])
            send(writer, 10)
            receive(writer, 10, 0)

        count = log.read_text().count(marker) + 1
        job = pool.submit(submit_timeline_point, writer, red)
        wait_for_marker(log, server, marker, count=count)
        request_red_frame(peer, target)
        wait_timeline_point(other, clear_red_frame(other, 9030))
        read_red_frame(other, 9030)
        if job.done() or select.select([peer], [], [], 0)[0]:
            raise RuntimeError('inherited framebuffer failed to isolate its reader')
        wait_timeline_point(writer, job.result(timeout=5))
        receive_frame(peer)

        send(peer, 3, [target])
        send(peer, 10)
        receive(peer, 10, 0)
        allocate_framebuffer(peer, target)
        job = pool.submit(submit_timeline_point, writer, red)
        wait_for_marker(log, server, marker, count=count + 1)
        new_frame = [*bind_framebuffer(target), *clear_words(0, 0x3f800000)]
        wait_timeline_point(peer, submit_timeline_point(peer, new_frame))
        request_red_frame(peer, target)
        receive_frame(peer, GREEN)
        if job.done():
            raise RuntimeError('old native framebuffer blocked a different generation of its ID')
        wait_timeline_point(writer, job.result(timeout=5))
        send(writer, 15, [0x10a5])  # GET_PARAM(RETIRE_PROOF)
        if receive(writer, 15, 2) != (1, 1):
            raise RuntimeError('retained generation close proof unavailable')
        request = (4, 0, 1, 0)  # CLOSE, no resource ID, nonzero nonce
        deadline = time.monotonic() + 5
        while True:
            send(writer, 0x110, request)
            result, *echo = receive(writer, 0x110, 5)
            if tuple(echo) != request or result not in (0, 1):
                raise RuntimeError('retained generation close proof refused')
            if not result:
                break
            if time.monotonic() >= deadline:
                raise RuntimeError('retained generation did not close')
            time.sleep(.01)
    print('PASS detached framebuffer reserves only its live generation across ID reuse')


def setup_triangle(sock, target, vertices):
    for args in ([target, 2, 67, 2, 16, 16, 1, 1, 0, 0, 0],
                 [vertices, 0, 64, 1 << 4, 48, 1, 1, 1, 0, 0, 0]):
        send(sock, CREATE_GLOBAL, args)
        if receive(sock, CREATE_GLOBAL, 1) != (0,):
            raise RuntimeError('triangle resource allocation failed')
    coords = struct.unpack('=12I', struct.pack('=12f', -1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1))
    send(sock, 6, [
        *create_shader(0, b'VERT\nDCL IN[0]\nDCL OUT[0], POSITION\nMOV OUT[0], IN[0]\nEND\n'),
        *create_shader(1, b'FRAG\nDCL OUT[0], COLOR\nIMM[0] FLT32 {1, 0, 0, 1}\nMOV OUT[0], IMM[0]\nEND\n', handle=2),
        31 | (2 << 16), 1, 0,  # vertex shader
        31 | (2 << 16), 2, 1,  # fragment shader
        1 | (1 << 8) | (11 << 16), 3, 0, 0, *((15 << 27,) * 8),  # full color mask
        2 | (1 << 8) | (1 << 16), 3,  # BIND_OBJECT(blend)
        1 | (5 << 8) | (5 << 16), 4, 0, 0, 0, 31,  # one RGBA32F vertex element
        2 | (5 << 8) | (1 << 16), 4,
        9 | (23 << 16), vertices, 0, 0, 0, 0, 0, 0, 0, 48, 1, 1, *coords,
        6 | (3 << 16), 16, 0, vertices,
        1 | (8 << 8) | (5 << 16), target, target, 67, 0, 0,
        5 | (3 << 16), 1, 0, target,
        4 | (7 << 16), 0, 0x41000000, 0x41000000, 0x3f000000,
        0x41000000, 0x41000000, 0x3f000000,
    ])
    send(sock, 10)
    receive(sock, 10, 0)


def draw_red_frame(sock):
    return submit_timeline_point(sock, [
        7 | (8 << 16), 1 << 2, 0, 0, 0, 0, 0, 0, 0,  # clear black
        8 | (12 << 16), 0, 3, 4, 0, 0, 0, 0, 0, 0, 0, 0xffffffff, 0,
    ])


def request_red_frame(sock, target):
    # TRANSFER_GET: resource, level, stride/layer_stride, box, byte count.
    send(sock, 4, [target, 0, 64, 0, 0, 0, 0, 16, 16, 1, 1024])


def receive_frame(sock, rgba=RED):
    with sock.makefile('rb', buffering=0) as stream:
        data = bytearray()
        while len(data) < 1024:
            pixels = stream.read(1024 - len(data))
            if not pixels:
                raise RuntimeError('frame readback stopped before 1024 bytes')
            data.extend(pixels)
    if data != rgba * 256:
        raise RuntimeError('framebuffer readback produced the wrong pixels')


def read_red_frame(sock, target):
    request_red_frame(sock, target)
    receive_frame(sock)


def timeline_wait_fd(sock, ident):
    send(sock, 23, [0, 5000, ident, 1, 0])
    receive(sock, 23, 0)
    return receive_fd(sock)


def create_blob_fd(sock, ident):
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
    return receive_fd(sock)


def create_blob(sock, ident):
    fd = create_blob_fd(sock, ident)
    try:
        if os.fstat(fd).st_size != 16384:  # GPUD exposes whole 16 KiB pinning granules.
            raise RuntimeError('HOST3D backing size does not match pinning granularity')
        if os.pread(fd, 16384, 0) != bytes(16384):
            raise RuntimeError('fresh pinned HOST3D bytes are not zero-filled')
    finally:
        os.close(fd)
    send(sock, 3, [ident])
    send(sock, 10)
    receive(sock, 10, 0)  # Orders RESOURCE_UNREF.


def check_pending_blob(path, log, server, other):
    with context(path, 'slow-host3d-backing') as creator, \
         ThreadPoolExecutor(max_workers=1) as pool:
        target = 9026
        job = pool.submit(create_blob, creator, target)
        wait_for_marker(log, server, 'synthetic VirGL HOST3D pin held')
        send(other, ATTACH_GLOBAL, [target])
        if receive(other, ATTACH_GLOBAL, 1) != (errno.EBUSY,):
            raise RuntimeError('an unpinned blob was attachable')
        send(other, CREATE_GLOBAL, resource_args(target))
        if receive(other, CREATE_GLOBAL, 1) != (errno.EEXIST,):
            raise RuntimeError('new allocation replaced the reserved blob ID')
        with os.fdopen(timeline_wait_fd(other, clear_red_frame(other, 9027)), 'rb', buffering=0) as ready:
            if not select.select([ready], [], [], 1)[0] or ready.read(1) != b'\x01':
                raise RuntimeError('rendering waited for an unrelated blob mapping')
        read_red_frame(other, 9027)
        if job.done():
            raise RuntimeError('blob mapping completed before unrelated rendering')
        job.result(timeout=5)
        send(other, CREATE_GLOBAL, resource_args(target))
        if receive(other, CREATE_GLOBAL, 1) != (0,):
            raise RuntimeError('retired HOST3D ID could not be reserved again')
    print('PASS unrelated render during HOST3D pin; reserved ID and zero fill preserved')


def check_proven_pinned_release(path, log, server, other):
    with context(path, 'slow-native-pinned-release') as owner:
        send(owner, 15, [0x10a5])
        if receive(owner, 15, 2) != (1, 1):
            raise RuntimeError('pinned retirement proof unavailable')
        target, src = 9052, 9053
        with os.fdopen(create_blob_fd(owner, target), 'rb', buffering=0) as backing:
            send(owner, CREATE_GLOBAL, [src, 0, 64, 16, 4096, 1, 1, 1, 0, 0, 0])
            if receive(owner, CREATE_GLOBAL, 1) != (0,):
                raise RuntimeError('could not create pinned-release copy source')
            pixel, = struct.unpack('=I', GREEN)
            upload = [9 | (12 << 16), src, 0, 0, 0, 0, 0, 0, 0, 4, 1, 1, pixel]
            copy = [17 | (13 << 16), target, 0, 0, 0, 0, src, 0, 0, 0, 0, 4, 1, 1]
            wait_timeline_point(owner, submit_timeline_point(owner, [*upload, *copy]))
            if os.pread(backing.fileno(), 4, 0) != GREEN:
                raise RuntimeError('GPU copy into the pinned mapping has the wrong bytes')

            request = (3, target, 1, 0)  # OWNER, resource ID, nonzero nonce.

            def retire():
                send(owner, 0x110, request)
                result, *echo = receive(owner, 0x110, 5)
                if tuple(echo) != request or result not in (0, 1):
                    raise RuntimeError(f'pinned release proof refused: {result}, {echo}')
                return result

            marker = 'synthetic VirGL pinned buffer release held'
            deadline = time.monotonic() + 5
            while marker not in log.read_text(errors='replace'):
                # The first turn can only emit the independent native proof fence.
                if retire() != 1:
                    raise RuntimeError('pinned release bypassed the helper')
                if server.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError('pinned release did not reach the helper')
                time.sleep(.01)
            send(other, CREATE_GLOBAL, resource_args(target))
            if receive(other, CREATE_GLOBAL, 1) != (errno.EEXIST,):
                raise RuntimeError('pinned ID was freed before native release')
            wait_timeline_point(other, clear_red_frame(other, 9054))
            read_red_frame(other, 9054)
            if retire() != 1:
                raise RuntimeError('unrelated rendering waited for pinned release')
            deadline = time.monotonic() + 5
            while retire():
                if time.monotonic() >= deadline:
                    raise RuntimeError('pinned native release did not certify retirement')
                time.sleep(.01)
            if os.pread(backing.fileno(), 4, 0) != GREEN:
                raise RuntimeError('native release altered the still-owned file')
            send(other, CREATE_GLOBAL, resource_args(target))
            if receive(other, CREATE_GLOBAL, 1) != (0,):
                raise RuntimeError('pinned ID remained reserved after release proof')
    print('PASS proven private HOST3D release excludes just its ID and preserves backing bytes')


def check_new_context_release(path, log, server):
    with context(path, 'release-bystander') as other:
        create_blob(other, 8900)
        with context(path, 'slow-native-context-unbind', await_create=False) as created:
            wait_for_marker(log, server, 'synthetic guest GL context unbind begin')
            start = time.monotonic()
            create_blob(other, 8901)
            elapsed = time.monotonic() - start
            if elapsed >= 1:
                raise RuntimeError(f'CREATE_BLOB waited {elapsed:.3f}s on a new context being released under the GL lock')
            receive(created, 10, 0)
            create_blob(created, 8902)    # the released context binds again for its owner's requests
    print(f'PASS independent GL work={elapsed:.3f}s while a new context is released')


def wait_for_marker(log, process, marker=FENCE_WAIT_MARKER, *, count=1):
    deadline = time.monotonic() + 6
    while time.monotonic() < deadline:
        if log.read_text(errors='replace').count(marker) >= count:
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
        # Release virglrenderer suppresses warning-level synthetic test markers.
        env['VIRGL_LOG_LEVEL'] = 'warning'
        # Only this native stand-in runs LVP; Mesa Zink excludes CPU Vulkan
        # devices unless the host test explicitly opts into software rendering.
        env['LIBGL_ALWAYS_SOFTWARE'] = 'true'
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        query_read, query_write = os.pipe()
        with log.open('w') as output, os.fdopen(query_read, 'rb') as query_in, \
             os.fdopen(query_write, 'wb', buffering=0) as query_gate:
            env['GPUD_HOST_TEST_VIRGL_QUERY_GATE'] = str(query_in.fileno())
            server = subprocess.Popen([str(executable), str(work / 'vtest'), str(work / 'render')],
                                      env=env, stdout=output, stderr=output, pass_fds=(query_in.fileno(),))
            try:
                for _ in range(200):
                    if (work / 'vtest').exists():
                        break
                    if server.poll() is not None:
                        raise RuntimeError('gpud exited during startup')
                    time.sleep(.05)
                else:
                    raise RuntimeError('vtest did not start')
                check_new_context_release(work / 'vtest', log, server)
                check_first_context_transition(work / 'vtest', log, server)
                check_unbound_shared_detach(work / 'vtest', log, server)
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
                    # A core marker (SUBMIT2 with no command dwords) starts
                    # from an unbound EGL thread, unlike a submit with a NOP.
                    with os.fdopen(timeline_wait_fd(other, submit_timeline_point(other, ())), 'rb', buffering=0) as fence_only:
                        if not select.select([fence_only], [], [], 2)[0] or fence_only.read(1) != b'\x01':
                            raise RuntimeError('fence-only submit did not retire on its own context')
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
                    check_subcontext_lane(work / 'vtest', log, server, other)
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
                    with context(work / 'vtest', 'slow-native-readback') as reading, \
                         context(work / 'vtest', 'same-attachment-waits-for-readback') as joining, \
                         context(work / 'vtest', 'existing-readback-attachment') as shared:
                        target = 9012
                        with os.fdopen(timeline_wait_fd(reading, clear_red_frame(reading, target)), 'rb', buffering=0) as drawn:
                            if not select.select([drawn], [], [], 5)[0] or drawn.read(1) != b'\x01':
                                raise RuntimeError('frame for readback did not finish drawing')
                        send(shared, ATTACH_GLOBAL, [target])
                        if receive(shared, ATTACH_GLOBAL, 1) != (0,):
                            raise RuntimeError('could not share the framebuffer before readback')
                        request_red_frame(reading, target)
                        wait_for_marker(log, server, 'synthetic guest native readback begin')
                        send(joining, ATTACH_GLOBAL, [target])
                        request_red_frame(shared, target)
                        with os.fdopen(timeline_wait_fd(other, clear_red_frame(other, 9013)), 'rb', buffering=0) as independent:
                            if not select.select([independent], [], [], 1)[0] or independent.read(1) != b'\x01':
                                raise RuntimeError('unrelated rendering waited for a shared readback')
                        read_red_frame(other, 9013)
                        if select.select([reading, joining, shared], [], [], 0)[0]:
                            raise RuntimeError('same-resource transfer or attach overtook the held transfer')
                        receive_frame(reading)
                        if receive(joining, ATTACH_GLOBAL, 1) != (0,):
                            raise RuntimeError('attachment did not resume after readback')
                        receive_frame(shared)
                        read_red_frame(joining, target)
                        print('PASS shared readback overlaps unrelated rendering; same-resource peers see the exact bytes')
                    with context(work / 'vtest', 'slow-native-dispatch') as compute, \
                         context(work / 'vtest', 'shared-compute-reader') as reader, \
                         context(work / 'vtest', 'existing-attachments') as peer, \
                         context(work / 'vtest', 'slow-native-framebuffer-clear') as alias_peer, \
                         tempfile.TemporaryFile(dir=work) as shared_fd, \
                         tempfile.TemporaryFile(dir=work) as unrelated_fd, \
                         ThreadPoolExecutor(max_workers=1) as pool:
                        frame = 9016
                        setup_triangle(other, frame, 9017)
                        with os.fdopen(timeline_wait_fd(other, draw_red_frame(other)), 'rb', buffering=0) as warm:
                            if not select.select([warm], [], [], 5)[0] or warm.read(1) != b'\x01':
                                raise RuntimeError('triangle setup did not complete')
                        read_red_frame(other, frame)
                        target = 9015
                        words = compute_store_words(compute, target)
                        for ident in (target, frame):
                            send(peer, ATTACH_GLOBAL, [ident])
                            if receive(peer, ATTACH_GLOBAL, 1) != (0,):
                                raise RuntimeError('initial shared attachment failed')
                        os.ftruncate(shared_fd.fileno(), 4096)
                        os.ftruncate(unrelated_fd.fileno(), 4096)
                        import_shm(compute, 0x80000001, shared_fd.fileno())
                        import_shm(other, 0x80000002, unrelated_fd.fileno())
                        alias_id = 0x80000003
                        import_shm(alias_peer, alias_id, shared_fd.fileno())
                        job = pool.submit(submit_timeline_point, compute, words)
                        wait_for_marker(log, server, 'synthetic guest slow-native-dispatch begin')
                        send(reader, ATTACH_GLOBAL, [target])
                        send(peer, 6, [0])  # Opaque batch with the buffer already attached.
                        send(peer, 10)
                        send(alias_peer, 6, [0])
                        send(alias_peer, 10)
                        with os.fdopen(timeline_wait_fd(other, draw_red_frame(other)), 'rb', buffering=0) as independent:
                            if not select.select([independent], [], [], 1)[0] or independent.read(1) != b'\x01':
                                raise RuntimeError('unrelated rendering waited for compute dispatch')
                        read_red_frame(other, frame)
                        if job.done() or select.select([reader, peer, alias_peer], [], [], 0)[0]:
                            raise RuntimeError('same-buffer or same-file access overtook the writer')
                        ident = job.result(timeout=5)
                        if receive(reader, ATTACH_GLOBAL, 1) != (0,):
                            raise RuntimeError('shared buffer attachment did not resume after dispatch')
                        receive(peer, 10, 0)
                        receive(alias_peer, 10, 0)
                        with os.fdopen(timeline_wait_fd(compute, ident), 'rb', buffering=0) as written:
                            if not select.select([written], [], [], 5)[0] or written.read(1) != b'\x01':
                                raise RuntimeError('compute output fence did not retire')
                        send(reader, 4, [target, 0, 4, 0, 0, 0, 0, 4, 1, 1, 4])
                        with reader.makefile('rb') as stream:
                            if stream.read(4) != struct.pack('=I', 16909060):
                                raise RuntimeError('a shared SSBO did not preserve compute output')
                        print('PASS disjoint imports overlap; aliased IDs and same-buffer peers wait')
                        check_retained_import(compute, alias_peer, alias_id, other, log, server)
                    check_import_refresh(work / 'vtest', log, server, other)
                    check_import_release(work / 'vtest', log, server, other)
                    check_native_fence_submit(work / 'vtest', log, server, other)
                    check_native_proof_fence(work / 'vtest', log, server, other)
                    check_foreign_proof_fence(work / 'vtest', log, server, other)
                    check_framebuffer_clear(work / 'vtest', log, server, other)
                    check_query_pending_clear(work / 'vtest', log, server, other, query_gate)
                    check_retained_framebuffer(work / 'vtest', log, server, other)
                    check_shared_copy(work / 'vtest', log, server, other)
                    check_inline_upload(work / 'vtest', log, server, other)
                    check_blitter_lane(work / 'vtest', log, server, other)
                    check_pending_blob(work / 'vtest', log, server, other)
                    check_proven_pinned_release(work / 'vtest', log, server, other)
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
