#!/usr/bin/env python3
"""Guest pages on the vtest wire (gpud_guest.h): GET_PARAM(0x10A7), SET_LIMITS, the pool chunks (GIVE/TAKE/SUBSCRIBE), Venus blobs over guest
pages (RESOURCE_CREATE_BLOB_PAGES in run chunks), their import into another context by id, GUEST_BLOB proofs by id on a connection without a
context (a lost context's 1,100 blobs too), CONTEXT_CLOSING, refused overlapping hand-overs and GUEST_PAGES_RELEASE (EBUSY while contexts live).
A sparse file stands for guest RAM (GPUD_GUEST_MEM); the Venus capset must say use_guest_vram.

usage: vtest-guest-pages.py [path-to-gpud-host]    (default build/gpud/host/install/bin/gpud-host; needs a Vulkan ICD, e.g. lavapipe)
"""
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
CREATE_RENDERER, RES_UNREF, PING, PROTOCOL_VERSION, GET_PARAM, GET_CAPSET, CONTEXT_INIT = 8, 3, 10, 11, 15, 16, 17
SYNC_CREATE, SYNC_WAIT, SUBMIT_CMD2 = 19, 23, 24
IMPORT, RETIRE, RETIRE_LIST = 0x100, 0x110, 0x129
PARAM_GUEST_GPU = 0x10A7
SET_LIMITS, SIZE_3D, CREATE_STORAGE, BLOB_PAGES, POOL_GIVE, POOL_TAKE, POOL_SUBSCRIBE, PAGES_RELEASE = 0x120, 0x121, 0x122, 0x123, 0x124, 0x125, 0x126, 0x127
PARAM_BLOB_TICKETS, BLOB_TICKET = 0x10AA, 0x12A
PARAM_PROGRAM = 0x10AB
BLOB_HOST3D = 2
ENOENT, EBUSY, EINVAL = 2, 16, 22
MIB = 1 << 20
CHUNK, ANY_CHUNK = 2 * MIB, 0xffffffff
failures = []


def check(name, ok, detail=''):
    print(('ok   ' if ok else 'FAIL ') + name + (' ' + str(detail) if detail else ''))
    if not ok:
        failures.append(name)


class Conn:
    def __init__(self, path, name, capset=None, program=()):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(10)
        self.s.connect(str(path))
        raw = name.encode() + b'\0'
        self.s.sendall(struct.pack('=II', len(raw), CREATE_RENDERER) + raw)
        self.send(PROTOCOL_VERSION, [4])
        assert self.recv(PROTOCOL_VERSION, 1) == (4,)
        if capset is not None:
            self.send(CONTEXT_INIT, [capset, *program])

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

    def recv_any(self, cmd):
        head = self.s.recv(8, socket.MSG_WAITALL)
        count, got = struct.unpack('=II', head)
        assert got == cmd, (got, cmd)
        return struct.unpack('=%dI' % count, self.s.recv(4 * count, socket.MSG_WAITALL)) if count else ()


def run_chunks(conn, cmd, lead, runs, per=128):
    """Send `runs` [(addr, length)] after the `lead` words in chunks of `per`; returns every reply."""
    replies = []
    for start in range(0, len(runs), per):
        part = runs[start:start + per]
        words = list(lead) + [len(runs), start, len(part)]
        for addr, length in part:
            words += [addr & 0xffffffff, addr >> 32, length]
        conn.send(cmd, words)
        replies.append(conn.recv_any(cmd))
    return replies


def chunk_runs(index):
    base = 256 * MIB + index * CHUNK
    return [(base + (3 - r) * CHUNK // 4, CHUNK // 4) for r in range(4)]


def main():
    exe = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else ROOT / 'build/gpud/host/install/bin/gpud-host'
    tmp = Path(tempfile.mkdtemp(prefix='vtest-guest-pages-', dir=os.environ.get('TMPDIR', '.')))
    guest = tmp / 'guest-ram'
    with open(guest, 'wb') as f:
        f.truncate(1024 * MIB)
    env = dict(os.environ)
    env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
    env['GPUD_GUEST_MEM'] = str(guest)
    env.setdefault('PS5WL_GPUD_TEST_VIRGL', '1')
    log = tmp / 'gpud.log'
    with open(log, 'wb') as f:
        server = subprocess.Popen([str(exe), str(tmp / 'vtest'), str(tmp / 'render')], env=env, stderr=f)
    passed = False
    try:
        for _ in range(100):
            if (tmp / 'vtest').exists():
                break
            if server.poll() is not None:
                raise RuntimeError('gpud-host exited')
            time.sleep(0.05)
        anchor = Conn(tmp / 'vtest', 'anchor')
        anchor.send(GET_PARAM, [PARAM_GUEST_GPU])
        check('get_param_guest_gpu', anchor.recv(GET_PARAM, 2) == (1, 2))
        anchor.send(SET_LIMITS, [3 << 30 & 0xffffffff, 0, 1 << 30, 0])
        check('set_limits', anchor.recv(SET_LIMITS, 1) == (0,))

        sub = Conn(tmp / 'vtest', 'pool-subscriber')
        sub.send(POOL_SUBSCRIBE)
        check('subscribe_initial_wanted_256_mib', sub.recv(POOL_SUBSCRIBE, 1) == (256 * MIB // CHUNK,))

        # any free id may be given and any empty chunk taken back, in any order
        for i in (2, 0, 3, 1):
            check('give_chunk_%d' % i, run_chunks(anchor, POOL_GIVE, [i], chunk_runs(i), per=3) == [(0,), (0,)])
        check('give_present_refused', run_chunks(anchor, POOL_GIVE, [2], chunk_runs(5)) == [(EINVAL,)])
        check('give_overlapping_pages_refused', run_chunks(anchor, POOL_GIVE, [6], chunk_runs(1)) == [(EINVAL,)])
        anchor.send(POOL_TAKE, [1, 0])
        check('take_middle', anchor.recv(POOL_TAKE, 2) == (0, 1))
        anchor.send(POOL_TAKE, [1, 0])
        check('take_absent_refused', anchor.recv(POOL_TAKE, 2) == (EINVAL, 1))
        check('give_again', run_chunks(anchor, POOL_GIVE, [1], chunk_runs(1)) == [(0,)])
        anchor.send(PAGES_RELEASE)
        status, lo, hi = anchor.recv(PAGES_RELEASE, 3)
        check('mapped_bytes_pool', (status, lo | hi << 32) == (0, 4 * CHUNK), (status, lo | hi << 32))

        a = Conn(tmp / 'vtest', 'venus-a', capset=4)
        a.send(GET_CAPSET, [4, 0])
        caps = a.recv_any(GET_CAPSET)
        check('venus_capset_use_guest_vram', caps[0] == 1 and caps[-1] == 1, caps[-1] if caps else None)

        size = 64 * 1024
        runs = [(600 * MIB, 32 * 1024), (700 * MIB + 16 * 1024, 32 * 1024)]
        replies = run_chunks(a, BLOB_PAGES, [BLOB_HOST3D, 1, size, 0, 0, 0], runs, per=1)
        check('blob_pages_chunk_reply', replies[0] == (0,), replies)
        check('blob_pages_final_reply', len(replies[1]) == 2 and replies[1][0] == 0 and replies[1][1] >= 0x80000000, replies[1])
        res = replies[1][1]
        anchor.send(PAGES_RELEASE)
        status, lo, hi = anchor.recv(PAGES_RELEASE, 3)
        check('mapped_bytes_with_blob', lo | hi << 32 == 4 * CHUNK + 64 * 1024, lo | hi << 32)
        bad = run_chunks(a, BLOB_PAGES, [BLOB_HOST3D, 1, size, 0, 0, 0], [(2048, 16 * 1024)])
        check('blob_pages_unaligned_run_refused', bad == [(EINVAL, 0)], bad)
        bad = run_chunks(a, BLOB_PAGES, [BLOB_HOST3D, 1, size, 0, 0, 0], [(700 * MIB, 64 * 1024)])
        check('blob_pages_over_live_blob_refused', bad == [(EINVAL, 0)], bad)
        bad = run_chunks(a, BLOB_PAGES, [BLOB_HOST3D, 1, size, 0, 0, 0], [(256 * MIB, 64 * 1024)])
        check('blob_pages_over_pool_chunk_refused', bad == [(EINVAL, 0)], bad)
        anchor.send(PAGES_RELEASE)
        check('release_busy_with_contexts', anchor.recv(PAGES_RELEASE, 3)[0] == EBUSY)

        anchor.send(GET_PARAM, [PARAM_PROGRAM])
        check('programs_offered', anchor.recv(GET_PARAM, 2) == (1, 1))
        b = Conn(tmp / 'vtest', 'venus-b', capset=4, program=(4711, 0))
        b.send(IMPORT, [res, size, 0, 1])
        check('import_by_id', b.recv(IMPORT, 1) == (0,))
        b.send(IMPORT, [0xffffffff, size, 0, 1])
        check('import_unknown_refused', b.recv(IMPORT, 1) == (ENOENT,))
        b.send(IMPORT, [res, 2 * size, 0, 1])
        check('import_oversize_refused', b.recv(IMPORT, 1) == (EINVAL,))

        nonce = [0]

        def proof(ident, wait=3.0):
            """GUEST_BLOB [6, id, nonce] on the anchor (no context): the blob's pages by id, independent of its owner's connection."""
            deadline = time.time() + wait
            while True:
                nonce[0] += 1
                anchor.send(RETIRE, [6, ident, nonce[0], 0])
                status = anchor.recv(RETIRE, 5)
                if status[0] != 1 or time.time() > deadline:
                    return status[0]
                time.sleep(0.02)

        b.send(RES_UNREF, [res])
        check('importer_gone_creator_holds', proof(res, 0.2) == 1)
        anchor.send(PAGES_RELEASE)
        status, lo, hi = anchor.recv(PAGES_RELEASE, 3)
        check('creator_still_mapped', lo | hi << 32 == 4 * CHUNK + 64 * 1024, lo | hi << 32)
        a.send(RES_UNREF, [res])
        check('blob_proof_done', proof(res) == 0)
        check('blob_proof_reported_once', proof(res) == 2)
        anchor.send(PAGES_RELEASE)
        status, lo, hi = anchor.recv(PAGES_RELEASE, 3)
        check('blob_unmapped', lo | hi << 32 == 4 * CHUNK, lo | hi << 32)
        b.send(IMPORT, [res, size, 0, 1])
        check('import_after_unref_refused', b.recv(IMPORT, 1) == (ENOENT,))

        # a lost context: its connection closes with 1,100 live blobs and no UNREF; every one is still proved by id on the anchor
        lost = Conn(tmp / 'vtest', 'venus-lost', capset=4)
        ids = []
        for i in range(1100):
            replies = run_chunks(lost, BLOB_PAGES, [BLOB_HOST3D, 1, 16 * 1024, 0, 0, 0], [(800 * MIB + i * 16 * 1024, 16 * 1024)])
            ids.append(replies[0][1] if replies[0][0] == 0 else 0)
        check('lost_context_blobs_created', all(ids), sum(1 for i in ids if not i))
        lost.s.close()
        outcomes = [proof(i, 5.0) for i in ids[:100]]
        check('lost_context_blobs_proved', outcomes == [0] * 100, sorted(set(outcomes)))
        # the rest 64 at a time (RETIRE_LIST), with one id nobody knows
        started, left, refused, frame = time.monotonic(), ids[100:] + [max(ids) + 1000], [], 0
        while left and time.monotonic() - started < 5:
            asked, frame = left[:64], frame + 1
            anchor.send(RETIRE_LIST, [len(asked), frame, 6] + [w for n, ident in enumerate(asked) for w in (ident, n + 1, 0)])
            n, echo, done_lo, done_hi, refused_lo, refused_hi = anchor.recv(RETIRE_LIST, 6)
            done, no = done_lo | done_hi << 32, refused_lo | refused_hi << 32
            assert (n, echo, done & no) == (len(asked), frame, 0)
            refused += [ident for i, ident in enumerate(asked) if no >> i & 1]
            left = left[64:] + [ident for i, ident in enumerate(asked) if not (done | no) >> i & 1]
        check('lost_context_every_blob_proved_in_lists', not left and refused == [max(ids) + 1000], f'{len(left)} left, refused {refused}')
        check('lists_are_quick', time.monotonic() - started < 1, f'{time.monotonic() - started:.3f}s for {len(ids) - 99}')

        # tickets: a blob's id is known before the blob is made; the answers fill the tickets up again, one is good for one blob of its own connection
        anchor.send(GET_PARAM, [PARAM_BLOB_TICKETS])
        check('tickets_offered', anchor.recv(GET_PARAM, 2) == (1, 64))
        t = Conn(tmp / 'vtest', 'venus-tickets', capset=4)

        def ticket_blob(conn, ticket, addr, length=64 * 1024, per=128):
            half = length // 2
            return run_chunks(conn, BLOB_TICKET, [BLOB_HOST3D, 1, length, 0, 0, 0, ticket], [(addr, half), (addr + length, half)], per)

        first = ticket_blob(t, 0, 860 * MIB)[0]
        check('ticket_first_answer', first[0] == 0 and first[1] >= 0x80000000 and first[2] == 64 and first[4] == 4096, first)
        tickets, made, units = list(range(first[3], first[3] + first[2])), [first[1]], first[4]
        for i in range(200):
            ticket = tickets.pop(i % len(tickets))
            answers = ticket_blob(t, ticket, 861 * MIB + i * 128 * 1024, per=1 if i % 2 else 128)
            check_ok = answers[-1][:3] == (0, ticket, 1) and answers[-1][4] == 1 and (len(answers) == 1 or answers[0] == (0,))
            if not check_ok:
                check('ticket_blob_%d' % i, False, answers)
                break
            tickets.append(answers[-1][3])
            made.append(ticket)
        check('ticket_blobs_have_their_ids', len(made) == 201 and len(set(made + tickets)) == 201 + 64)
        spent = ticket_blob(t, made[-1], 890 * MIB)[0]
        check('ticket_spent_refused', spent[0] == EINVAL and spent[1] == 0, spent)
        foreign = ticket_blob(b, tickets[0], 890 * MIB)[0]
        check('ticket_of_another_connection_refused', foreign[0] == EINVAL, foreign)
        for ident in made:
            t.send(RES_UNREF, [ident])
        outcomes = {proof(ident) for ident in made}
        check('ticket_blobs_proved', outcomes == {0}, outcomes)
        t.s.close()

        # CONTEXT_CLOSING: no reply bytes; the connection stays for its UNREFs
        closing = Conn(tmp / 'vtest', 'venus-closing', capset=4)
        replies = run_chunks(closing, BLOB_PAGES, [BLOB_HOST3D, 1, size, 0, 0, 0], [(900 * MIB, 64 * 1024)])
        closing.send(0x128)
        closing.send(PING)
        check('closing_has_no_reply', closing.recv(PING, 0) == ())
        closing.send(RES_UNREF, [replies[0][1]])
        outcome = proof(replies[0][1])
        check('closing_blob_proved', outcome == 0, outcome)
        closing.s.close()

        # the fences of a program that closes are still answered: what it submitted before CONTEXT_CLOSING runs to its end (300 calls of
        # vkEnumerateInstanceVersion, for which the Vulkan loader reads directories: the server reads CONTEXT_CLOSING long before the last one)
        last = Conn(tmp / 'vtest', 'venus-last-frame', capset=4)
        last.send(SYNC_CREATE, [0, 0])
        sync, = last.recv(SYNC_CREATE, 1)
        last.send(SYNC_WAIT, [0, 0xffffffff, sync, 1, 0])
        last.recv(SYNC_WAIT, 0)
        _, (bell,), _, _ = socket.recv_fds(last.s, 1, 1)
        work = struct.pack('=IIQ', 137, 0, 1) * 300
        body = struct.pack('=12I', 1, 1, 12, len(work) // 4, 9, 1, 0, 0, 0, sync, 1, 0) + work
        last.s.sendall(struct.pack('=II', len(body) // 4, SUBMIT_CMD2) + body + struct.pack('=II', 0, 0x128))
        check('closing_answers_the_last_fences', select.select([bell], [], [], 10)[0] and os.read(bell, 1) == b'\1')
        os.close(bell)
        last.send(PING)
        check('closing_keeps_the_connection', last.recv(PING, 0) == ())
        last.s.close()

        anchor.send(SIZE_3D, [0, 2, 1, 0x2, 256, 256, 1, 1, 0, 0, 0])
        status = anchor.recv(SIZE_3D, 4)
        check('size_3d_answers', status[0] in (0, 19), status)   # 19 = ENODEV: no virgl renderer in this server
        gl = None
        if status[0] == 0:
            # our Zink takes the pages (Mesa 0198) and they stay mapped; a GL driver that does not (no ps5wl_storage_take) is refused and they are unmapped again
            gl = Conn(tmp / 'vtest', 'virgl', capset=2)
            args = [7, 2, 1, 0x2, 256, 256, 1, 1, 0, 0, 0]
            replies = run_chunks(gl, CREATE_STORAGE, args, [(800 * MIB, 256 * 1024)])
            anchor.send(PAGES_RELEASE)
            status, lo, hi = anchor.recv(PAGES_RELEASE, 3)
            mapped = (lo | hi << 32) - 4 * CHUNK
            check('storage_taken_or_refused_and_unmapped', (replies, mapped) in (([(0,)], 256 * 1024), ([(EINVAL,)], 0)), (replies, mapped))
            gl.send(PING)
            check('alive_virgl', gl.recv(PING, 0) == ())

            # LOST: the connection that created a texture closes without a proof, while another one has the texture
            anchor.send(GET_PARAM, [0x10A9])
            check('lost_offered', anchor.recv(GET_PARAM, 2) == (1, 1))
            lost = Conn(tmp / 'vtest', 'lost', capset=2)
            lost.send(GET_PARAM, [0x10A5])
            check('lost_proofs', lost.recv(GET_PARAM, 2) == (1, 3))
            taken = []
            for i, ident in enumerate((8, 9)):
                taken += run_chunks(lost, CREATE_STORAGE, [ident] + args[1:], [((801 + i) * MIB, 256 * 1024)])
            if taken == [(0,), (0,)]:
                def lost_proof(ident, seconds):
                    until = time.monotonic() + seconds
                    while True:
                        anchor.send(RETIRE, [8, ident, 1, 0])
                        answer = anchor.recv(RETIRE, 5)[0]
                        if answer != 1 or time.monotonic() > until:
                            return ('done', 'pending', 'refused')[answer]
                        time.sleep(0.01)

                importer = Conn(tmp / 'vtest', 'importer', capset=2)
                importer.send(GET_PARAM, [0x10A5])
                importer.recv(GET_PARAM, 2)
                importer.send(0x101, [8])
                check('lost_attach', importer.recv(0x101, 1) == (0,))
                check('lost_waits_for_its_connection', lost_proof(9, 0.2) == 'pending')
                lost.s.close()
                outcome = lost_proof(9, 5)
                check('lost_storage_proved', outcome == 'done', outcome)
                outcome = lost_proof(8, 0.3)
                check('lost_waits_for_the_importer', outcome == 'pending', outcome)
                anchor.send(RETIRE_LIST, [2, 1, 8, 8, 1, 0, 9, 2, 0])
                outcome = anchor.recv(RETIRE_LIST, 6)
                check('lost_in_a_list', outcome == (2, 1, 2, 0, 0, 0), outcome)
                importer.s.close()
                outcome = lost_proof(8, 5)
                check('lost_imported_storage_proved', outcome == 'done', outcome)
                anchor.send(PAGES_RELEASE)
                status, lo, hi = anchor.recv(PAGES_RELEASE, 3)
                check('lost_storage_unmapped', (lo | hi << 32) - 4 * CHUNK == mapped, (lo | hi << 32) - 4 * CHUNK)

        # the guest is short of memory: what no allocation uses goes back, but for what it can spare
        taken = []
        for spare in (2, 2, 2, 0, 0, 0):
            anchor.send(POOL_TAKE, [ANY_CHUNK, spare])
            taken.append(anchor.recv(POOL_TAKE, 2))
        check('take_any', [t[0] for t in taken] == [0, 0, EBUSY, 0, 0, EBUSY] and sorted(t[1] for t in taken if not t[0]) == [0, 1, 2, 3], taken)
        for name, c in (('venus_a', a), ('venus_b', b), ('anchor', anchor)):
            c.send(PING)
            check('alive_' + name, c.recv(PING, 0) == ())
        a.s.close()
        b.s.close()
        if gl:
            gl.s.close()
        deadline = time.time() + 10
        while True:
            anchor.send(PAGES_RELEASE)
            status, lo, hi = anchor.recv(PAGES_RELEASE, 3)
            if status == 0 or time.time() > deadline:
                break
            time.sleep(0.05)
        check('nothing_mapped', (status, lo | hi << 32) == (0, 0), (status, lo | hi << 32))
        sub.s.close()
        passed = not failures
    finally:
        server.terminate()
        try:
            server.wait(10)
        except subprocess.TimeoutExpired:
            server.kill()
        if not passed:
            print(log.read_text(errors='replace')[-20000:], file=sys.stderr)
        for p in tmp.iterdir():
            p.unlink()
        tmp.rmdir()
    if failures:
        print('FAILED:', ' '.join(failures))
        return 1
    print('vtest-guest-pages: PASS')
    return 0


if __name__ == '__main__':
    sys.exit(main())
