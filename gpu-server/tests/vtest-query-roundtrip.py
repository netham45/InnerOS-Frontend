#!/usr/bin/env python3
"""GL query results through gpud on the in-place (ATTACH_RUNS) route.

usage: vtest-query-roundtrip.py build/gpud/host-virgl-inplace/gpud-host-inplace
Mesa's virgl driver gets an occlusion/timer query's availability and value by polling a host-written struct in a
small guest buffer resource (virgl_host_query_state {query_state, result_size, result}): vrend's
vrend_check_query() writes it into the resource's iov (the guest backing) when the host query completed. On the
console that iov is the borrowed RAMMAP window over guest pages, so the write must land in guest RAM; if the
resource has no backing at that time the struct goes to a host-only pointer and the guest sees NEW forever
(GL_QUERY_RESULT_AVAILABLE never true: an application waiting on it never advances).
This test drives the exact commands (CREATE_OBJECT query, BEGIN/END_QUERY, GET_QUERY_RESULT with wait) and reads the
guest RAM file the window aliases.
"""
import importlib.util
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('vtest_import', Path(__file__).with_name('vtest-import.py'))
wire = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wire)
spec2 = importlib.util.spec_from_file_location('vtest_attach_runs', Path(__file__).with_name('vtest-attach-runs.py'))
ar = importlib.util.module_from_spec(spec2)
spec2.loader.exec_module(ar)
SUBMIT_CMD, CREATE, ATTACH_RUNS, GET_STATUS = 6, 0x102, 0x10A, 0x109

# command numbers straight from the pinned virglrenderer header
proto = (ROOT / 'build/gpud/sources/virglrenderer-1.2.0/src/virgl_protocol.h').read_text()
enum = proto[proto.index('enum virgl_context_cmd'):]
enum = enum[:enum.index('};')]
names = re.findall(r'VIRGL_CCMD_[A-Z0-9_]+', enum)
CCMD = {n: i for i, n in enumerate(names)}
OBJ = re.search(r'enum virgl_object_type \{(.*?)\};', proto, re.S).group(1)
OBJ = {n: i for i, n in enumerate(re.findall(r'VIRGL_OBJECT_[A-Z0-9_]+', OBJ))}
QUERY_NEW, QUERY_DONE = 0, 1
CUSTOM = 1 << 17   # VIRGL_BIND_CUSTOM: a host-system-memory buffer (what Mesa creates for a query result struct)


def cmd(op, obj, length):
    return CCMD[op] | (OBJ[obj] << 8 if obj else 0) | (length << 16)


def run(exe):
    failures = []

    def check(name, ok):
        print(('ok   ' if ok else 'FAIL ') + name, flush=True)
        if not ok:
            failures.append(name)

    with tempfile.TemporaryDirectory(prefix='winevenus-query-', dir=ROOT / 'build/gpud') as scratch:
        path = Path(scratch)
        guest = path / 'guest-ram'
        with open(guest, 'wb') as f:
            f.truncate(ar.RAM)
        gfd = os.open(guest, os.O_RDWR)
        put = lambda off, data: os.pwrite(gfd, data, off)
        get = lambda off, n: os.pread(gfd, n, off)
        env = dict(os.environ)
        env['PS5WL_GPUD_TEST_VIRGL'] = '1'
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        log = open(path / 'gpud.log', 'w+')
        server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render'), str(guest)], env=env, stderr=log)
        conns = []
        try:
            for _ in range(200):
                log.seek(0)
                if 'gpud inplace ready' in log.read():
                    break
                if server.poll() is not None:
                    log.seek(0)
                    raise RuntimeError('gpud exited before ready: ' + log.read())
                time.sleep(0.05)
            else:
                raise RuntimeError('gpud did not arm RAMMAP within 10 seconds')
            a = wire.Conn(path / 'vtest', 'query-ctx', capset=2)
            conns.append(a)

            def submit(words):
                a.send(SUBMIT_CMD, words)
                a.send(GET_STATUS)
                return a.recv(GET_STATUS, 1)[0]

            def query_round(label, rid, qh, backing, off, qtype):
                """create a query over resource rid, run begin/end/get(wait); returns the struct the guest sees"""
                pre = struct.pack('<IIQ', 0xdead, 0xbeef, 0x1122334455667788)
                if backing:
                    put(off, pre)
                words = [cmd('VIRGL_CCMD_CREATE_OBJECT', 'VIRGL_OBJECT_QUERY', 4), qh, qtype, 0, rid]
                words += [cmd('VIRGL_CCMD_BEGIN_QUERY', None, 1), qh]
                words += [cmd('VIRGL_CCMD_END_QUERY', None, 1), qh]
                words += [cmd('VIRGL_CCMD_GET_QUERY_RESULT', None, 2), qh, 1]
                rc = submit(words)
                check('%s: query commands consumed (rc=%d)' % (label, rc), rc == 0)
                return struct.unpack('<IIQ', get(off, 16)) if backing else None

            # 1. the normal order: buffer created, backing attached, then the query
            rid, off = 201, 0x300000
            check('query buffer created', ar.status(a, CREATE, [rid, 0, 64, CUSTOM, 16, 1, 1, 1, 0, 0, 0]) == 0)
            check('query buffer backing attached (one RAMMAP window)',
                  ar.status(a, ATTACH_RUNS, [rid, 1, 0, 1] + ar.run_words([(off, 0x1000)])) == 0)
            st = query_round('occlusion query', rid, 1, True, off, 0)
            check('guest RAM holds query_state=DONE after GET_QUERY_RESULT(wait) (host wrote through the window): %r' % (st,),
                  st is not None and st[0] == QUERY_DONE)
            check('result_size is 4 (counter) and the sample count is 0 (nothing drawn)', st[1] == 4 and st[2] == 0)

            # 2. a TIMESTAMP-elapsed (timer) query: 8-byte result path
            rid2, off2 = 202, 0x310000
            check('second query buffer', ar.status(a, CREATE, [rid2, 0, 64, CUSTOM, 16, 1, 1, 1, 0, 0, 0]) == 0)
            check('second backing attached',
                  ar.status(a, ATTACH_RUNS, [rid2, 1, 0, 1] + ar.run_words([(off2, 0x1000)])) == 0)
            st2 = query_round('timer query (TIMESTAMP=4)', rid2, 2, True, off2, 4)
            check('timer query reaches DONE with an 8-byte result: %r' % (st2,),
                  st2 is not None and st2[0] == QUERY_DONE and st2[1] == 8)

            # 2b. timestamp: Mesa issues END only (glQueryCounter); consecutive timestamps must be non-zero and non-decreasing
            ts = []
            for i in range(3):
                rid4 = 210 + i
                check('timestamp query buffer %d' % i, ar.status(a, CREATE, [rid4, 0, 64, CUSTOM, 16, 1, 1, 1, 0, 0, 0]) == 0)
                check('timestamp backing %d' % i,
                      ar.status(a, ATTACH_RUNS, [rid4, 1, 0, 1] + ar.run_words([(0x330000 + i * 0x1000, 0x1000)])) == 0)
                words = [cmd('VIRGL_CCMD_CREATE_OBJECT', 'VIRGL_OBJECT_QUERY', 4), 20 + i, 4, 0, rid4,
                         cmd('VIRGL_CCMD_END_QUERY', None, 1), 20 + i,
                         cmd('VIRGL_CCMD_GET_QUERY_RESULT', None, 2), 20 + i, 1]
                submit(words)
                time.sleep(0.2)
                ts.append(struct.unpack('<IIQ', get(0x330000 + i * 0x1000, 16)))
            print('info timestamp queries (END only): %r' % (ts,))
            check('timestamp (glQueryCounter) results arrive and are non-zero / non-decreasing',
                  all(t[0] == QUERY_DONE and t[1] == 8 and t[2] > 0 for t in ts) and ts[0][2] <= ts[1][2] <= ts[2][2])

            # 3. the production route: every guest execbuffer is a SUBMIT_CMD2 with a sync point (fence). vrend checks
            # waiting queries when that fence retires (before it signals), so once the sync is signalled the result is
            # in guest RAM. 30 rounds, no sleeps: wait on the sync fd.
            import array, select, socket
            a.send(19, [0, 0])
            sync_id = a.recv(19, 1)[0]

            def fenced(words, value):
                batch_cmd_off = 1 + 8
                sync_off = batch_cmd_off + len(words)
                p = [1, 1, batch_cmd_off, len(words), sync_off, 1, 0, 0, 0] + words + [sync_id, value & 0xffffffff, value >> 32]
                a.send(24, p)
                a.send(23, [0, 5000, sync_id, value & 0xffffffff, value >> 32])
                a.recv(23, 0)
                data, anc, flags, _ = a.s.recvmsg(1, socket.CMSG_SPACE(4))
                fds = array.array('i')
                fds.frombytes(anc[0][2])
                fd = fds[0]
                ready = bool(select.select([fd], [], [], 5)[0])
                os.close(fd)
                a.send(GET_STATUS)
                return ready and a.recv(GET_STATUS, 1)[0] == 0

            ok, misses = True, 0
            for i in range(30):
                put(off, struct.pack('<IIQ', 0, 0, 0))
                words = [cmd('VIRGL_CCMD_BEGIN_QUERY', None, 1), 1, cmd('VIRGL_CCMD_END_QUERY', None, 1), 1,
                         cmd('VIRGL_CCMD_GET_QUERY_RESULT', None, 2), 1, 1]
                done = fenced(words, i + 1)
                got = struct.unpack('<I', get(off, 4))[0]
                if not done or got != QUERY_DONE:
                    misses += 1
                    print('   fenced round %d done=%s state=%d' % (i, done, got))
                ok &= done and got == QUERY_DONE
            check('30 fenced begin/end/get rounds: query_state=DONE is in guest RAM when the sync fence signals', ok)

            # 3b. an UNFENCED submit (legacy SUBMIT_CMD) leaves a waiting query until some later fence retires: nothing polls
            # for queries on their own (vrend checks them in check_fences / the async-fence poll only). Informational.
            late = 0
            for i in range(20):
                put(off, struct.pack('<IIQ', 0, 0, 0))
                words = [cmd('VIRGL_CCMD_BEGIN_QUERY', None, 1), 1, cmd('VIRGL_CCMD_END_QUERY', None, 1), 1,
                         cmd('VIRGL_CCMD_GET_QUERY_RESULT', None, 2), 1, 1]
                submit(words)
                if struct.unpack('<I', get(off, 4))[0] != QUERY_DONE:
                    late += 1
            print('info unfenced SUBMIT_CMD: %d/20 queries still NEW right after the submit (completed only by a later fence retire)' % late)

            # 4. the failure mode: no backing at completion -> nothing reaches the guest (documents what a missed attach does)
            rid3, off3 = 203, 0x320000
            check('unbacked query buffer created', ar.status(a, CREATE, [rid3, 0, 64, CUSTOM, 16, 1, 1, 1, 0, 0, 0]) == 0)
            put(off3, struct.pack('<IIQ', 0xdead, 0xbeef, 0x1122334455667788))
            query_round('unbacked query', rid3, 3, False, off3, 0)
            check('without a backing the guest page is untouched (query would stay NEW for the guest)',
                  struct.unpack('<IIQ', get(off3, 16)) == (0xdead, 0xbeef, 0x1122334455667788))
            check('connection alive', a.alive() and server.poll() is None)
        except Exception:
            log.seek(0)
            print('--- gpud log tail ---\n' + log.read()[-3000:], flush=True)
            raise
        finally:
            for c in conns:
                try:
                    c.s.close()
                except Exception:
                    pass
            server.terminate()
            try:
                server.wait(5)
            except subprocess.TimeoutExpired:
                server.kill()
            os.close(gfd)
    print('VTEST_QUERY_ROUNDTRIP_RESULT %s (%d failed)' % ('PASS' if not failures else 'FAIL', len(failures)))
    return 1 if failures else 0


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    raise SystemExit(run(Path(sys.argv[1]).resolve()))
