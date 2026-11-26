"""Wire-level vtest regressions; no Vulkan driver calls are needed."""
import array
import os
import select
import socket
import time
import struct


def run(path):
    def connect():
        s = socket.socket(socket.AF_UNIX)
        s.settimeout(3)
        s.connect(str(path))
        name = b'protocol-test\0'
        s.sendall(struct.pack('=II', len(name), 8) + name)
        return s

    def send(s, cmd, words=()):
        s.sendall(struct.pack('=II', len(words), cmd) + struct.pack('='+str(len(words))+'I', *words))

    def receive(s, cmd, count):
        data = bytearray()
        while len(data) < (count+2)*4:
            part = s.recv((count+2)*4-len(data))
            if not part:
                raise RuntimeError('unexpected vtest EOF')
            data.extend(part)
        values = struct.unpack('='+str(count+2)+'I', data)
        assert values[:2] == (count, cmd), values
        return values[2:]

    def waitfd(s, points, timeout=1000, any_=False):
        words = [int(any_), timeout]
        for ident, value in points:
            words.extend([ident, value, 0])
        send(s, 23, words)
        receive(s, 23, 0)
        data, ancillary, flags, _ = s.recvmsg(1, socket.CMSG_SPACE(4))
        assert data == b'\0' and not flags
        fds = array.array('i')
        assert len(ancillary) == 1 and ancillary[0][:2] == (socket.SOL_SOCKET, socket.SCM_RIGHTS)
        fds.frombytes(ancillary[0][2])
        assert len(fds) == 1
        return fds[0]

    # A partial header must not block command processing on another connection.
    with connect() as stalled, connect() as s:
        stalled.sendall(b'\x01')
        send(s, 10); receive(s, 10, 0)
        send(s, 11, [4]); assert receive(s, 11, 1) == (4,)
        send(s, 15, [1]); assert receive(s, 15, 2) == (1, 64)
        send(s, 19, [0,0]); first, = receive(s, 19, 1)
        send(s, 19, [0,0]); second, = receive(s, 19, 1)
        fd = waitfd(s, [(first, 3), (second, 5)], any_=True)
        try:
            assert not select.select([fd], [], [], 0)[0]
            send(s, 22, [second,5,0])
            assert select.select([fd], [], [], 3)[0]
            assert os.read(fd, 2) == b'\x01'
        finally:
            os.close(fd)
        fd = waitfd(s, [(first, 3)], timeout=1)
        try:
            assert select.select([fd], [], [], 3)[0]
            assert os.read(fd, 2) == b'\x01'
        finally:
            os.close(fd)
        send(s, 21, [second]); assert receive(s, 21, 2) == (5,0)
        send(s, 20, [first]); send(s, 20, [second])
        send(s, 0xffffffff)
        assert s.recv(1) == b''
    print('vtest-protocol: stalled-peer isolation, pipe ANY/timeout, sync read/write, malformed disconnect PASS')


def run_many(path):
    """One anchor plus many live Venus contexts; reject only at the real cap."""
    live = []

    def connect(name, capset=None):
        s = socket.socket(socket.AF_UNIX)
        s.settimeout(3)
        try:
            s.connect(str(path))
            encoded = name.encode() + b'\0'
            s.sendall(struct.pack('=II', len(encoded), 8) + encoded)
            s.sendall(struct.pack('=III', 1, 11, 4))
            reply = s.recv(12, socket.MSG_WAITALL)
            assert reply == struct.pack('=III', 1, 11, 4), (name, reply)
            if capset is not None:
                s.sendall(struct.pack('=III', 1, 17, capset))
            s.sendall(struct.pack('=II', 0, 10))
            assert s.recv(8, socket.MSG_WAITALL) == struct.pack('=II', 0, 10), name
            return s
        except BaseException:
            s.close()
            raise

    try:
        live.append(connect('guest-anchor'))
        # Exceeds the old PS5 cap of four while real Venus contexts coexist.
        for i in range(15):
            live.append(connect('desktop-client-' + str(i), 4))
        for i in range(48):
            live.append(connect('short-lived-probe-' + str(i)))
        assert len(live) == 64
        with socket.socket(socket.AF_UNIX) as extra:
            extra.settimeout(3)
            extra.connect(str(path))
            try:
                extra.sendall(struct.pack('=II', 6, 8) + b'extra\0')
                assert extra.recv(1) == b'', '65th client was not rejected'
            except (BrokenPipeError, ConnectionResetError):
                pass
        # Real CONTEXT_INITs are freed on close before a new user process
        # takes their slot; prove a restart can create the same 15 contexts.
        for s in live[1:16]:
            s.close()
        del live[1:16]
        for i in range(15):
            deadline = time.monotonic() + 5
            while True:
                try:
                    live.append(connect('restarted-client-' + str(i), 4))
                    break
                except (AssertionError, BrokenPipeError, ConnectionResetError, TimeoutError):
                    if time.monotonic() >= deadline:
                        raise
                    time.sleep(0.05)  # Let the prior worker finish synchronous destroy.
        assert len(live) == 64
    finally:
        for s in live:
            s.close()
    print('vtest-many: 64 live connections, 15 Venus contexts, restart, 65th rejection PASS')

def run_venus_blob_refusal(path):
    """A failed six-word Venus blob must preserve its live GPU context."""
    with socket.socket(socket.AF_UNIX) as s:
        s.settimeout(10)
        s.connect(str(path))
        name = b'venus-blob-refusal\0'
        s.sendall(struct.pack('=II', len(name), 8) + name)
        s.sendall(struct.pack('=III', 1, 11, 4))
        assert s.recv(12, socket.MSG_WAITALL) == struct.pack('=III', 1, 11, 4)
        s.sendall(struct.pack('=III', 1, 17, 4))
        for size, expected in ((0x80000000, 12), (0, 22)):
            # 2 GiB exceeds native gpud's per-context quota without ever
            # reserving the guest size. Zero bytes tests parameter refusal.
            s.sendall(struct.pack('=8I', 6, 18, 2, 1, size, 0, 0, 0))
            reply = s.recv(16, socket.MSG_WAITALL)
            assert reply == struct.pack('=4I', 2, 18, 0, expected), reply
            s.sendall(struct.pack('=II', 0, 10))
            assert s.recv(8, socket.MSG_WAITALL) == struct.pack('=II', 0, 10)
    print('vtest-venus-blob-refusal: ENOMEM/EINVAL replies and context reuse PASS')


def run_burst(path):
    """A 64-client login burst must fit the listener backlog before any PING."""
    clients = []
    try:
        for i in range(64):
            s = socket.socket(socket.AF_UNIX)
            s.settimeout(5)
            s.connect(str(path))
            name = ('burst-%d' % i).encode() + b'\0'
            s.sendall(struct.pack('=II', len(name), 8) + name +
                      struct.pack('=III', 1, 11, 4))
            clients.append(s)
        for s in clients:
            assert s.recv(12, socket.MSG_WAITALL) == struct.pack('=III', 1, 11, 4)
            s.sendall(struct.pack('=II', 0, 10))
            assert s.recv(8, socket.MSG_WAITALL) == struct.pack('=II', 0, 10)
    finally:
        for s in clients:
            s.close()
    print('vtest-burst: 64 simultaneous queued handshakes and pings PASS')
