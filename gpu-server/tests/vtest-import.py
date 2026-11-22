#!/usr/bin/env python3
"""S1 wire-level regressions: gpud-wide resource ids, GET_PARAM(RESOURCE_IMPORT), GPUD_VCMD_RESOURCE_IMPORT.  No Vulkan commands are submitted.

usage: vtest-import.py [path-to-gpud-host]            (default build/gpud/host/install/bin/gpud-host; needs a Vulkan ICD, e.g. lavapipe)
       vtest-import.py --standin path-to-virgl_test_server   the same wire contract against virglrenderer's own vtest server + the test-only parity patch 0008 (the FreeBSD
                                                              stand-in's server, built natively here): a handful of gpud-specific checks are skipped, see STANDIN below
"""
import array
import mmap
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
CREATE_RENDERER, RES_UNREF, PROTOCOL_VERSION, GET_PARAM, GET_CAPSET, CONTEXT_INIT, CREATE_BLOB = 8, 3, 11, 15, 16, 17, 18
IMPORT = 0x100
PARAM_IMPORT = 0x100
BLOB_HOST3D = 2
EEXIST, EINVAL, ENOENT = 17, 22, 2
failures = []


def check(name, ok, detail=''):
    print(('ok   ' if ok else 'FAIL ') + name + (' ' + str(detail) if detail else ''))
    if not ok:
        failures.append(name)


class Conn:
    def __init__(self, path, name, capset=4):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(10)
        self.s.connect(str(path))
        raw = name.encode() + b'\0'
        self.s.sendall(struct.pack('=II', len(raw), CREATE_RENDERER) + raw)
        self.send(PROTOCOL_VERSION, [4])
        assert self.recv(PROTOCOL_VERSION, 1) == (4,)
        self.send(CONTEXT_INIT, [capset])

    def send(self, cmd, words=()):
        self.s.sendall(struct.pack('=II', len(words), cmd) + struct.pack('=%dI' % len(words), *words))

    def recv(self, cmd, count):
        want = (count + 2) * 4
        data = bytearray()
        while len(data) < want:
            part = self.s.recv(want - len(data))
            if not part:
                raise RuntimeError('vtest EOF')
            data.extend(part)
        values = struct.unpack('=%dI' % (count + 2), data)
        assert values[:2] == (count, cmd), values
        return values[2:]

    def recv_fd(self):
        data, ancillary, flags, _ = self.s.recvmsg(1, socket.CMSG_SPACE(4))
        assert data == b'\0' and not flags and len(ancillary) == 1, (data, ancillary, flags)
        fds = array.array('i')
        fds.frombytes(ancillary[0][2])
        return fds[0]

    def send_fd(self, fd):
        self.s.sendmsg([b'\0'], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array('i', [fd]))])

    def blob(self, size=4096):
        # blob_id 0 + MAPPABLE: a plain server-owned SHM resource (what ring buffers use); no VkDeviceMemory is needed for the wire test
        self.send(CREATE_BLOB, [BLOB_HOST3D, 1, size & 0xffffffff, size >> 32, 0, 0])
        res, = self.recv(CREATE_BLOB, 1)
        return res, self.recv_fd()

    def do_import(self, res, size, fd):
        self.send(IMPORT, [res, size & 0xffffffff, size >> 32, 0])
        self.send_fd(fd)
        status, = self.recv(IMPORT, 1)
        return status

    def alive(self):
        try:
            self.send(10)  # PING_PROTOCOL_VERSION
            self.recv(10, 0)
            return True
        except Exception:
            return False


def main():
    standin = len(sys.argv) > 2 and sys.argv[1] == '--standin'
    exe = Path(sys.argv[2]) if standin else Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / 'build/gpud/host/install/bin/gpud-host'
    tmp = Path(tempfile.mkdtemp(prefix='vtest-import-'))
    env = dict(os.environ)
    env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
    if not standin:
        env['GPUD_HOST_IDLE_PROBE'] = str(tmp / 'probe')
    if standin:
        command = [str(exe), '--no-virgl', '--venus', '--no-fork', '--multi-clients', '--socket-path', str(tmp / 'vtest')]
        if (exe.parent.parent / 'lib').exists():
            env['LD_LIBRARY_PATH'] = str(exe.parent.parent / 'lib') + ':' + env.get('LD_LIBRARY_PATH', '')
        env['RENDER_SERVER_EXEC_PATH'] = str(next(exe.parent.parent.rglob('virgl_render_server'), ''))
    else:
        command = [str(exe), str(tmp / 'vtest'), str(tmp / 'render')]
    server = subprocess.Popen(command, env=env, stderr=subprocess.PIPE, text=True)
    try:
        for _ in range(100):
            if (tmp / 'vtest').exists():
                break
            if server.poll() is not None:
                raise RuntimeError('gpud-host exited: ' + server.stderr.read())
            time.sleep(0.05)
        a = Conn(tmp / 'vtest', 'import-a')
        b = Conn(tmp / 'vtest', 'import-b')
        for c in (a, b):
            c.send(GET_PARAM, [PARAM_IMPORT])
            check('get_param_import_supported', c.recv(GET_PARAM, 2) == (1, 1))
            c.send(GET_PARAM, [1])
            check('get_param_timelines_unchanged', c.recv(GET_PARAM, 2) == (1, 64))
            c.send(GET_PARAM, [0x101])
            check('get_param_unknown_invalid', c.recv(GET_PARAM, 2) == (0, 0))

        res_a, fd_a = a.blob()
        res_a2, fd_a2 = a.blob()
        res_b, fd_b = b.blob()
        check('ids_unique_across_connections', len({res_a, res_a2, res_b}) == 3 and 0 not in (res_a, res_a2, res_b), (res_a, res_a2, res_b))

        if not standin:   # ps5wl_gpud_wait_resource_idle() through gpud-host's probe socket (the function is in-process only)
            probe = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            for _ in range(100):
                try:
                    probe.connect(str(tmp / 'probe'))
                    break
                except OSError:
                    time.sleep(0.05)

            def idle(fd):
                ancillary = [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array('i', [fd]))] if fd is not None else []
                probe.sendmsg([b'x'], ancillary)
                return struct.unpack('i', probe.recv(4))[0]
            check('idle_wait_of_a_resource_is_idle', idle(fd_a) == 0)
            memfd = os.memfd_create('not-a-resource')
            check('idle_wait_of_a_foreign_object_is_nothing_to_wait_for', idle(memfd) == 0)
            os.close(memfd)
            check('idle_wait_without_descriptor_is_ebadf', idle(None) == -9)
            probe.close()

        # the importer registers the SAME id; the object is the one the exporter holds
        check('import_ok', b.do_import(res_a, 4096, fd_a) == 0)
        check('import_twice_eexist', b.do_import(res_a, 4096, fd_a) == EEXIST)
        check('import_size_larger_than_object', b.do_import(res_a2, 1 << 30, fd_a2) == EINVAL)
        if standin:   # STANDIN: it knows every resource of the process; gpud (trusted front end) registers any id the connection names
            check('import_unknown_resource', b.do_import(0x7fff0000, 4096, fd_a2) in (EINVAL, ENOENT))
        check('import_size_zero', b.do_import(res_a2, 0, fd_a2) == EINVAL)
        check('import_id_zero', b.do_import(0, 4096, fd_a2) == EINVAL)
        check('import_connection_survives_failures', b.alive())
        check('import_second_id_ok', b.do_import(res_a2, 4096, fd_a2) == 0)
        # the same id may be imported by yet another context, and into its own owner? (the owner has it: EEXIST)
        check('import_into_owner_eexist', a.do_import(res_a, 4096, fd_a) == EEXIST)
        c = Conn(tmp / 'vtest', 'import-c')
        check('import_third_context', c.do_import(res_a, 4096, fd_a) == 0)

        # the pages really are shared: the object the exporter handed out is the one a mapping sees
        with mmap.mmap(fd_a, 4096) as m1, mmap.mmap(fd_a, 4096) as m2:
            m1[0:4] = b'S1ok'
            check('fd_is_shared_memory', m2[0:4] == b'S1ok')

        # unref of an import removes it; a second unref is a protocol error that drops the connection (like any unknown id)
        b.send(RES_UNREF, [res_a])
        check('unref_import_keeps_connection', b.alive())
        check('reimport_after_unref', b.do_import(res_a, 4096, fd_a) == 0)
        b.send(RES_UNREF, [res_b])
        check('unref_own_blob', b.alive())
        b.send(RES_UNREF, [res_b])
        time.sleep(0.2)
        if not standin:   # STANDIN: upstream vtest ignores the unref of an unknown id
            check('unref_unknown_disconnects', not b.alive())

        # a command without its descriptor message is a protocol error
        d = Conn(tmp / 'vtest', 'import-d')
        d.send(IMPORT, [res_a, 4096, 0, 0])
        d.s.sendall(b'\0')  # data byte, but no SCM_RIGHTS
        time.sleep(0.2)
        check('import_without_descriptor_disconnects', not d.alive())
        # the owner is unaffected by importers going away
        check('owner_alive', a.alive())
    finally:
        server.terminate()
        try:
            server.wait(10)
        except subprocess.TimeoutExpired:
            server.kill()
    print('VTEST_IMPORT_RESULT %s (%d failed)' % ('FAIL' if failures else 'PASS', len(failures)))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
