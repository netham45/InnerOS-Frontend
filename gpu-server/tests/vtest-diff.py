#!/usr/bin/env python3
"""Wire-level differential test: gpud's vtest layer vs upstream virglrenderer's vtest server, same command sequences, Venus capset.

usage: vtest-diff.py GPUD_HOST_INPLACE UPSTREAM_BUILD_DIR
  UPSTREAM_BUILD_DIR = a meson build of the pinned virglrenderer with -Dvenus=true (vtest/virgl_test_server, server/virgl_render_server)

Each scenario opens fresh connections, sends the same requests to both servers and records what a client can observe: reply words, whether a
sync-wait fd is readable / pending / hung up, whether the connection survives. Values that are allocator-dependent (resource ids) are reduced
to their properties. A scenario whose observations differ prints DIFF with both sides; documented gpud dialect differences are listed in
EXPECTED and reported, not failed. Prints VTEST_DIFF_RESULT PASS when every other scenario matches.
"""
import importlib.util
import os
from pathlib import Path
import select
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('vtest_import', Path(__file__).with_name('vtest-import.py'))
wire = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wire)
sys.path.insert(0, str(ROOT / 'conformance'))
import run as harness  # noqa: E402

PING, PROTOCOL_VERSION, GET_PARAM, GET_CAPSET, CONTEXT_INIT, CREATE_BLOB, RES_UNREF = 10, 11, 15, 16, 17, 18, 3
SYNC_CREATE, SYNC_UNREF, SYNC_READ, SYNC_WRITE, SYNC_WAIT, SUBMIT2 = 19, 20, 21, 22, 23, 24
ANY, INF = 1, 0xffffffff
# gpud dialect, by design (see gpu-server/DESIGN.md):
# - blob-invalid-type: a refused blob is a [0, errno] reply on a live connection (the LKL core relies on it); upstream drops the client.
# - close-with-pending: gpud's wait fds are pipes (no eventfd on the PS5), so the waits of a dropped connection hang up; upstream's eventfd stays
#   silently pending. The client that owned them is gone; the LKL core treats a doorbell that hangs up without data as the context's loss
#   (dev_gpu.c "event/doorbell-EOF"), never as a signal.
EXPECTED = {'blob-invalid-type', 'close-with-pending'}


def fd_state(fd, wait_s=0.0):
    p = select.poll()
    p.register(fd, select.POLLIN)
    ev = p.poll(int(wait_s * 1000))
    if not ev:
        return 'pending'
    return 'readable' if ev[0][1] & select.POLLIN else 'hangup'


class Side:
    def __init__(self, kind, path):
        self.kind, self.path = kind, path

    def conn(self, name='diff'):
        return wire.Conn(self.path, name, capset=4)


def start_gpud(exe, d):
    env = harness.server_env(os.environ)
    with open(d / 'guest-ram', 'wb') as f:
        f.truncate(64 << 20)
    p = subprocess.Popen([str(exe), str(d / 'vtest'), str(d / 'render'), str(d / 'guest-ram')], env=env,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return p, d / 'vtest'


def start_upstream(build, d):
    env = harness.server_env(os.environ)
    env['RENDER_SERVER_EXEC_PATH'] = str(build / 'server/virgl_render_server')
    env['LD_LIBRARY_PATH'] = str(build / 'src') + ':' + env['LD_LIBRARY_PATH']
    p = subprocess.Popen([str(build / 'vtest/virgl_test_server'), '--venus', '--no-virgl', '--multi-clients', '--socket-path', str(d / 'vtest')],
                         env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return p, d / 'vtest'


def alive(c):
    try:
        return c.alive()
    except Exception:
        return False


def guarded(fn):
    def wrapped(side):
        try:
            return fn(side)
        except Exception as e:  # a dropped connection is an observation, not a harness error
            return ('exception', type(e).__name__)
    return wrapped


@guarded
def handshake(side):
    c = side.conn()
    obs = []
    c.send(PING)
    obs.append(('ping', c.recv(PING, 0)))
    c.send(GET_PARAM, [1])                               # VCMD_PARAM_MAX_TIMELINE_COUNT
    obs.append(('max-timelines', c.recv(GET_PARAM, 2)))
    c.send(GET_PARAM, [0x7777])
    obs.append(('unknown-param', c.recv(GET_PARAM, 2)))
    c.send(GET_CAPSET, [99, 0])
    obs.append(('unknown-capset', c.recv(GET_CAPSET, 1)))
    c.send(GET_CAPSET, [4, 1])
    obs.append(('venus-capset-v1', c.recv(GET_CAPSET, 1)))
    obs.append(('alive', alive(c)))
    return obs


@guarded
def context_init_twice(side):
    c = side.conn()
    c.send(CONTEXT_INIT, [4])                           # Conn already sent one: same capset again
    return [('alive-after-same-capset', alive(c))]


@guarded
def sync_values(side):
    c = side.conn()
    obs = []
    c.send(SYNC_CREATE, [5, 0])
    s, = c.recv(SYNC_CREATE, 1)
    obs.append(('id-nonzero', s != 0))
    for v in (3, 10):
        c.send(SYNC_WRITE, [s, v, 0])
        c.send(SYNC_READ, [s])
        obs.append(('read-after-write-%d' % v, c.recv(SYNC_READ, 2)))
    return obs


def wait(c, flags, timeout, points):
    words = [flags, timeout]
    for s, v in points:
        words += [s, v & 0xffffffff, v >> 32]
    c.send(SYNC_WAIT, words)
    c.recv(SYNC_WAIT, 0)
    return c.recv_fd()


@guarded
def sync_waits(side):
    c = side.conn()
    obs = []
    ids = []
    for v in (10, 0):
        c.send(SYNC_CREATE, [v, 0])
        ids.append(c.recv(SYNC_CREATE, 1)[0])
    a, b = ids
    cases = [('reached-zero-timeout', 0, 0, [(a, 7)]), ('unreached-zero-timeout', 0, 0, [(a, 11)]),
             ('unreached-50ms', 0, 50, [(a, 11)]), ('any-one-reached', ANY, 0, [(a, 11), (b, 0)]),
             ('all-one-unreached', 0, 0, [(a, 5), (b, 1)]), ('any-none-reached', ANY, 0, [(a, 11), (b, 1)])]
    fds = {}
    for name, flags, timeout, points in cases:
        fds[name] = wait(c, flags, timeout, points)
    time.sleep(0.3)
    c.send(PING)
    c.recv(PING, 0)                                      # the server has swept its waits past every deadline above
    for name, *_ in cases:
        obs.append((name, fd_state(fds[name], 0.1)))
        os.close(fds[name])
    # a pending infinite wait, a second one on the same sync, then the value is reached
    w1, w2 = wait(c, 0, INF, [(b, 2)]), wait(c, 0, INF, [(b, 2)])
    obs.append(('infinite-before', (fd_state(w1, 0.1), fd_state(w2, 0))))
    c.send(SYNC_WRITE, [b, 1, 0])
    obs.append(('infinite-at-lower', fd_state(w1, 0.1)))
    c.send(SYNC_WRITE, [b, 2, 0])
    obs.append(('infinite-after', (fd_state(w1, 1.0), fd_state(w2, 0.2))))
    os.close(w1)
    os.close(w2)
    # the client closes its copy of a pending wait, then the value is reached: the server must survive (no SIGPIPE)
    w3 = wait(c, 0, INF, [(b, 3)])
    os.close(w3)
    c.send(SYNC_WRITE, [b, 3, 0])
    obs.append(('alive-after-closed-waiter', alive(c)))
    # lowering a value does not wake a wait for the old value, and a wait reached later still fires
    c.send(SYNC_WRITE, [a, 1, 0])
    w4 = wait(c, 0, 1000, [(a, 2)])
    c.send(SYNC_WRITE, [a, 2, 0])
    obs.append(('lowered-then-reached', fd_state(w4, 0.5)))
    os.close(w4)
    return obs


@guarded
def sync_churn(side):
    """5000 create+unref: ids must keep coming (a long-lived Venus client creates and destroys fences/semaphores)."""
    c = side.conn()
    seen = set()
    for _ in range(5000):
        c.send(SYNC_CREATE, [0, 0])
        s, = c.recv(SYNC_CREATE, 1)
        seen.add(s)
        c.send(SYNC_UNREF, [s])
    return [('created-5000', True), ('alive', alive(c))]


@guarded
def sync_unref_read(side):
    c = side.conn()
    c.send(SYNC_CREATE, [4, 0])
    s, = c.recv(SYNC_CREATE, 1)
    c.send(SYNC_UNREF, [s])
    c.send(SYNC_READ, [s])
    try:
        r = c.recv(SYNC_READ, 2)
    except Exception as e:
        r = type(e).__name__
    return [('read-after-unref', r if isinstance(r, str) else 'reply')]


@guarded
def named_sync_not_reused(side):
    """a released sync that a pending wait still names must not come back as a new id (its waiter would be woken by a stranger)"""
    c = side.conn()
    c.send(SYNC_CREATE, [0, 0])
    s, = c.recv(SYNC_CREATE, 1)
    w = wait(c, 0, INF, [(s, 1)])
    c.send(SYNC_UNREF, [s])
    reused = False
    for _ in range(5000):
        c.send(SYNC_CREATE, [0, 0])
        t, = c.recv(SYNC_CREATE, 1)
        reused |= t == s
        c.send(SYNC_UNREF, [t])
    state = fd_state(w, 0.1)
    os.close(w)
    return [('named-id-reused', reused), ('old-wait', state), ('alive', alive(c))]


@guarded
def ready_at_receipt(side):
    """a wait whose point is already reached must be readable the moment the fd arrives (the guest polls with timeout 0 right away)"""
    c = side.conn()
    c.send(SYNC_CREATE, [1, 0])
    s, = c.recv(SYNC_CREATE, 1)
    late = 0
    for _ in range(2000):
        fd = wait(c, 0, 0, [(s, 1)])
        late += fd_state(fd, 0) != 'readable'
        os.close(fd)
    return [('not-readable-at-receipt', late)]


@guarded
def two_clients_isolated(side):
    """one client's sync writes never wake another client's waits, whatever ids each got"""
    a, b = side.conn('a'), side.conn('b')
    a.send(SYNC_CREATE, [0, 0])
    sa, = a.recv(SYNC_CREATE, 1)
    b.send(SYNC_CREATE, [0, 0])
    sb, = b.recv(SYNC_CREATE, 1)
    w = wait(b, 0, INF, [(sb, 1)])
    a.send(SYNC_WRITE, [sa, 1, 0])
    a.send(PING)
    a.recv(PING, 0)
    other = fd_state(w, 0.2)
    b.send(SYNC_WRITE, [sb, 1, 0])
    own = fd_state(w, 1.0)
    os.close(w)
    return [('woken-by-other-client', other), ('woken-by-own-write', own)]


@guarded
def close_with_pending(side):
    """a client that disconnects with a pending wait and a pending submit leaves the server serving others"""
    a = side.conn('a')
    a.send(SYNC_CREATE, [0, 0])
    s, = a.recv(SYNC_CREATE, 1)
    w = wait(a, 0, INF, [(s, 5)])
    hdr = 1 + 8
    a.send(SUBMIT2, [1, 1, hdr, 0, hdr, 1, 0, 0, 0] + [s, 1, 0])
    a.s.close()
    state = fd_state(w, 1.0)                              # the server drops the waiter with the connection: a hang-up, never "signalled"
    os.close(w)
    time.sleep(0.2)
    b = side.conn('b')
    return [('orphaned-wait', state), ('server-serves-next-client', alive(b))]


@guarded
def fence_submit(side):
    """a SUBMIT_CMD2 with no commands and one sync point on ring 0: the point is reached once the (empty) work retires"""
    c = side.conn()
    c.send(SYNC_CREATE, [0, 0])
    s, = c.recv(SYNC_CREATE, 1)
    w = wait(c, 0, INF, [(s, 1)])
    # one batch: flags=RING_IDX, cmd_offset, cmd_size=0, sync_offset, sync_count=1, ring_idx=0, reserved x2
    hdr = 1 + 8
    c.send(SUBMIT2, [1, 1, hdr, 0, hdr, 1, 0, 0, 0] + [s, 1, 0])
    state = fd_state(w, 3.0)
    c.send(SYNC_READ, [s])
    return [('point-reached', state), ('value', c.recv(SYNC_READ, 2))]


@guarded
def blob(side):
    c = side.conn()
    c.send(CREATE_BLOB, [2, 1, 4096, 0, 0, 0])          # HOST3D, MAPPABLE, 4 KiB, blob id 0 (Venus shmem)
    res, = c.recv(CREATE_BLOB, 1)
    fd = c.recv_fd()
    size = os.fstat(fd).st_size
    os.close(fd)
    c.send(RES_UNREF, [res])
    return [('id-nonzero', res != 0), ('fd-size>=4096', size >= 4096), ('alive', alive(c))]


@guarded
def blob_invalid_type(side):
    c = side.conn()
    c.send(CREATE_BLOB, [99, 1, 4096, 0, 0, 0])
    try:
        r = c.recv(CREATE_BLOB, 2)
    except Exception as e:
        r = type(e).__name__
    return [('reply', r), ('alive', alive(c))]


SCENARIOS = [('handshake', handshake), ('context-init-twice', context_init_twice), ('sync-values', sync_values),
             ('sync-waits', sync_waits), ('sync-churn', sync_churn), ('named-sync-not-reused', named_sync_not_reused),
             ('ready-at-receipt', ready_at_receipt), ('two-clients-isolated', two_clients_isolated),
             ('close-with-pending', close_with_pending),
             ('sync-unref-read', sync_unref_read),
             ('fence-submit', fence_submit), ('blob', blob), ('blob-invalid-type', blob_invalid_type)]


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    gpud, upstream = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    results = {}
    for kind, starter, arg in (('gpud', start_gpud, gpud), ('upstream', start_upstream, upstream)):
        with tempfile.TemporaryDirectory(prefix='vtest-diff-', dir=ROOT / 'build/gpud') as scratch:
            d = Path(scratch)
            for name, fn in SCENARIOS:
                proc, sock = starter(arg, d)           # a fresh server per scenario: one scenario's failure cannot leak
                try:
                    for _ in range(200):
                        if sock.exists():
                            break
                        time.sleep(0.05)
                    results[(kind, name)] = fn(Side(kind, sock))
                finally:
                    proc.terminate()
                    try:
                        proc.wait(10)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait()
                    sock.unlink(missing_ok=True)
    bad = []
    for name, _ in SCENARIOS:
        g, u = results[('gpud', name)], results[('upstream', name)]
        if g == u:
            print(f'MATCH    {name}: {g}')
        elif name in EXPECTED:
            print(f'EXPECTED {name}: gpud={g} upstream={u}')
        else:
            print(f'DIFF     {name}:\n   gpud     = {g}\n   upstream = {u}')
            bad.append(name)
    print('VTEST_DIFF_RESULT', 'FAIL ' + ','.join(bad) if bad else 'PASS')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
