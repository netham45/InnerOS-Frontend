#!/usr/bin/env python3
"""Snapshot retirement proofs against real vrend.

Run against a gpud-host built with -Dvirgl_gl=true and -Dc_args=-DPS5WL_GPUD_TEST_SLOW_GL_FENCE=1 (every blocking GL fence wait then takes 2 s):
    python3 gpu-server/tests/vtest-snapshot-proof.py build/gpud/host-slow/gpud-host

A RESOURCE_RETIRE proof of an importer detach (REF) or a final owner release (OWNER) is DONE only when every native span the stream started BEFORE the request
arrived has retired on the GPU, and not before; a stream that keeps submitting after the request must not postpone it (the proof used to chase the stream's
newest work and never finished while the stream kept submitting); the owner's release also needs every importer's reference dropped.

  early       one NOP submit, then the REF proof: PENDING for the whole 2 s fence, DONE after it (a proof that does not wait for the GPU returns DONE at once)
  continuous  the stream keeps submitting while the proof is polled: DONE after about one fence, long before the stream stops
  importers   the owner's release stays PENDING while an importer still holds its reference, DONE after the importer's proof
  list        RETIRE_LIST: several importer detaches are PENDING together for one fence and DONE together after it, also one that comes later but names the first
              frame; an entry that comes later waits for the work before it and keeps back no other; a detach of the same resource under a new number is not answered with the old one's DONE; the owner's
              releases are DONE together too, but one whose importer still holds it
  idle        a proof on a stream with nothing started since the last retired marker is DONE at once (one marker covers every proof it postdates)
"""
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
ATTACH_GLOBAL, CREATE_GLOBAL, RETIRE, GET_PARAM, CAP = 0x101, 0x102, 0x110, 15, 0x10A5
SUBMIT_CMD = 6
REF, BACKING, OWNER = 1, 2, 3
DONE, PENDING, REFUSED = 0, 1, 2
RETIRE_LIST, CAP_LIST, LIST_MAX = 0x129, 0x10A8, 64
FENCE_S = 2.0


def send(sock, command, words=()):
    sock.sendall(struct.pack('=II', len(words), command) + struct.pack(f'={len(words)}I', *words))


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


def context(path, name):
    sock = socket.socket(socket.AF_UNIX)
    sock.settimeout(20)
    sock.connect(str(path))
    label = name.encode() + b'\0'
    sock.sendall(struct.pack('=II', len(label), 8) + label)
    send(sock, 11, [4])
    if receive(sock, 11, 1) != (4,):
        raise RuntimeError('vtest protocol mismatch')
    send(sock, 17, [2])
    send(sock, 10)
    receive(sock, 10, 0)
    send(sock, GET_PARAM, [CAP])
    if receive(sock, GET_PARAM, 2) != (1, 3):
        raise RuntimeError('retirement proof not negotiated')
    return sock


def create(sock, ident):
    send(sock, CREATE_GLOBAL, [ident, 0, 64, 16, 64, 1, 1, 1, 0, 0, 0])
    assert receive(sock, CREATE_GLOBAL, 1) == (0,), 'create'


def attach(sock, ident):
    send(sock, ATTACH_GLOBAL, [ident])
    assert receive(sock, ATTACH_GLOBAL, 1) == (0,), 'attach'


def nop(sock):
    """One native span (a NOP command buffer), ordered by a ping so it has run when this returns."""
    send(sock, SUBMIT_CMD, [0])
    send(sock, 10)
    receive(sock, 10, 0)


def proof(sock, kind, ident, nonce):
    words = (kind, ident, nonce, 0)
    send(sock, RETIRE, words)
    status, *echo = receive(sock, RETIRE, 5)
    assert tuple(echo) == words, (status, echo, words)
    return status


def poll_done(sock, kind, ident, nonce, limit, between=None, step=0.02):
    """Poll until DONE; returns the seconds it took, or None at the limit."""
    t0 = time.monotonic()
    while True:
        status = proof(sock, kind, ident, nonce)
        if status == DONE:
            return time.monotonic() - t0
        assert status == PENDING, ('proof refused', kind, ident, status)
        if time.monotonic() - t0 > limit:
            return None
        if between:
            between()
        else:
            time.sleep(step)


def check_early(path):
    with context(path, 'owner') as a, context(path, 'slow-fence') as d:
        create(a, 101)
        attach(d, 101)
        nop(d)
        t = poll_done(d, REF, 101, 1, 10)
        assert t is not None, 'the REF proof never finished'
        assert t > 0.8 * FENCE_S, f'REF proof DONE after {t:.2f}s: it did not wait for the work started before it'
        assert t < 4 * FENCE_S, f'REF proof took {t:.2f}s'
    print(f'PASS early: REF proof waited {t:.2f}s for the GPU work it follows')


def check_continuous(path):
    with context(path, 'owner') as a, context(path, 'slow-fence') as d:
        create(a, 201)
        attach(d, 201)
        nop(d)
        stop = time.monotonic() + 12
        submits = [0]

        def keep_submitting():
            nop(d)
            submits[0] += 1

        t = poll_done(d, REF, 201, 1, 10, between=keep_submitting)
        assert t is not None, f'REF proof starved by {submits[0]} later submits'
        assert t < 3 * FENCE_S, f'REF proof took {t:.2f}s with a busy stream'
        assert t > 0.8 * FENCE_S and submits[0] > 20, (t, submits[0])
        assert time.monotonic() < stop
    print(f'PASS continuous: REF proof DONE after {t:.2f}s while the stream kept submitting ({submits[0]} later submits)')


def check_importers(path):
    with context(path, 'owner') as a, context(path, 'slow-fence') as d:
        create(a, 301)
        attach(d, 301)
        t0 = time.monotonic()
        while time.monotonic() - t0 < 0.5:
            status = proof(a, OWNER, 301, 1)
            assert status == PENDING, f'owner release was {status} while an importer holds a reference'
            time.sleep(0.02)
        assert poll_done(d, REF, 301, 1, 10) is not None, 'importer proof never finished'
        t = poll_done(a, OWNER, 301, 1, 10)
        assert t is not None, 'owner release never finished after the importer dropped its reference'
    print('PASS importers: OWNER stayed PENDING until the importer proof dropped its reference')


def retire_list(sock, frame, entries, kind=REF):
    """[(resource id, number, frame its work counts from)] -> the status of each."""
    send(sock, RETIRE_LIST, [len(entries), frame, kind] + [word for entry in entries for word in entry])
    n, echo, *bits = receive(sock, RETIRE_LIST, 6)
    assert (n, echo) == (len(entries), frame)
    done, refused = bits[0] | bits[1] << 32, bits[2] | bits[3] << 32
    assert not done & refused and not (done | refused) >> n
    return [DONE if done >> i & 1 else REFUSED if refused >> i & 1 else PENDING for i in range(n)]


def check_list(path):
    with context(path, 'owner') as a, context(path, 'slow-fence') as d:
        send(d, GET_PARAM, [CAP_LIST])
        assert receive(d, GET_PARAM, 2) == (1, LIST_MAX)
        idents = range(501, 501 + LIST_MAX)
        for ident in idents:
            create(a, ident)
            attach(d, ident)
        nop(d)
        early = [(ident, 1 + n, 1) for n, ident in enumerate(idents[:-2])]
        t0 = time.monotonic()
        assert set(retire_list(d, 1, early)) == {PENDING}, 'a detach was proved before the work it follows'
        time.sleep(0.2)                  # the marker for those is on its way: it does not cover what comes now
        nop(d)
        full, late = (idents[-2], LIST_MAX - 1, 1), (idents[-1], LIST_MAX, 2)    # full: wanted with the first, but there was no room in that list
        frame, after, asked = 2, {}, early + [full, late]
        while len(after) < LIST_MAX and time.monotonic() - t0 < 15:
            for (ident, *_), status in zip(asked, retire_list(d, frame, asked)):
                assert status != REFUSED, ident
                if status == DONE:
                    after.setdefault(ident, time.monotonic() - t0)
            frame += 1
            time.sleep(0.02)
        assert len(after) == LIST_MAX, f'{len(after)} of {LIST_MAX} detaches proved'
        first, last = min(after[i] for i, *_ in early), max(after[i] for i, *_ in early + [full])
        assert first > 0.8 * FENCE_S, f'a detach was DONE after {first:.2f}s: it did not wait for the work before it'
        assert last < 2 * FENCE_S, f'the last of {len(early)} detaches took {last:.2f}s: they waited one after the other'
        assert after[late[0]] > last + 0.5 * FENCE_S, 'the later detach did not wait for the work before it'
        attach(d, 501)
        nop(d)
        assert retire_list(d, frame, [(501, LIST_MAX + 1, frame)]) == [PENDING], 'a new detach got the answer of an earlier one'
        owners = [(ident, 1 + n, 1) for n, ident in enumerate(idents)]
        until = time.monotonic() + 1.0
        statuses, owner_frame = [PENDING], 0
        while statuses.count(PENDING) > (1 if owner_frame else 0) and time.monotonic() < until:
            owner_frame += 1
            statuses = retire_list(a, owner_frame, owners, OWNER)
            time.sleep(0.01)
        assert statuses == [PENDING] + [DONE] * (LIST_MAX - 1), f'owner releases {statuses}: the first still has its importer, no other'
    print(f'PASS list: {len(early)} detaches DONE after {first:.2f} to {last:.2f}s, a later one after {after[late[0]]:.2f}s')


def check_idle(path):
    with context(path, 'owner') as a, context(path, 'slow-fence') as d:
        create(a, 401)
        create(a, 402)
        attach(d, 401)
        attach(d, 402)
        nop(d)
        assert poll_done(d, REF, 401, 1, 10) is not None
        t = poll_done(d, REF, 402, 2, 10)
        assert t is not None and t < 0.5, f'second proof on an idle stream took {t}'
    print(f'PASS idle: the second proof was DONE after {t:.3f}s (the first marker covered it)')


def main(exe):
    with tempfile.TemporaryDirectory(prefix='snapshot-proof-', dir=ROOT / 'build/gpud') as scratch:
        path = Path(scratch)
        env = dict(os.environ, PS5WL_GPUD_TEST_VIRGL='1')
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        log = open(path / 'gpud.log', 'w+')
        server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render')], env=env, stderr=log)
        try:
            for _ in range(200):
                if (path / 'vtest').exists():
                    break
                time.sleep(0.05)
            for check in (check_early, check_continuous, check_importers, check_list, check_idle):
                check(path / 'vtest')
        except BaseException:
            log.seek(0)
            print(log.read()[-4000:], file=sys.stderr)
            raise
        finally:
            server.terminate()
            try:
                server.wait(20)
            except subprocess.TimeoutExpired:
                server.kill()


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit(f'usage: {sys.argv[0]} path/to/gpud-host (slow-GL-fence build)')
    main(Path(sys.argv[1]).resolve())
