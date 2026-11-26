#!/usr/bin/env python3
"""VCMD_SYNC_WAIT: a wait that times out must never look signalled, and must never hang up.

usage: vtest-sync-wait-timeout.py GPUD_HOST [--inplace]

Venus' vtest renderer (Mesa src/virtio/vulkan/vn_renderer_vtest.c, sync_wait_poll) polls the fd the server returns for the wait's own
timeout: readable = the syncs signalled (VK_SUCCESS), not readable = VK_TIMEOUT, a hang-up without data = VK_ERROR_DEVICE_LOST.  gpud used to
write the byte when a wait timed out, so every unready vkGetFenceStatus/vkWaitSemaphores poll answered "signalled": Zink over Venus then reset
command pools the host was still executing (lavapipe SIGSEGV in lvp_execute_cmd_buffer).  Prints VTEST_SYNC_WAIT_TIMEOUT_RESULT PASS|FAIL.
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
SYNC_CREATE, SYNC_WRITE, SYNC_WAIT = 19, 22, 23
FLAG_ANY = 1
failures = []


def check(name, ok, detail=''):
    print(('ok   ' if ok else 'FAIL ') + name + (' ' + str(detail) if detail else ''), flush=True)
    if not ok:
        failures.append(name)


def state(fd, wait_s):
    """'signalled', 'hangup' or 'pending' as the guest's poll would see it after wait_s seconds"""
    p = select.poll()
    p.register(fd, select.POLLIN)
    ev = p.poll(int(wait_s * 1000))
    if not ev:
        return 'pending'
    return 'signalled' if ev[0][1] & select.POLLIN else 'hangup'


def main():
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    exe = Path(sys.argv[1]).resolve()
    inplace = '--inplace' in sys.argv[2:]
    with tempfile.TemporaryDirectory(prefix='vtest-syncwait-', dir=ROOT / 'build/gpud') as scratch:
        path = Path(scratch)
        sys.path.insert(0, str(ROOT / 'conformance'))
        import run as harness   # the gpud host harness' server environment: Vulkan loader + lavapipe for vkr
        env = harness.server_env(os.environ)
        cmd = [str(exe), str(path / 'vtest'), str(path / 'render')]
        if inplace:
            with open(path / 'guest-ram', 'wb') as f:
                f.truncate(64 << 20)
            cmd.append(str(path / 'guest-ram'))
        server = subprocess.Popen(cmd, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            for _ in range(200):
                if (path / 'vtest').exists():
                    break
                time.sleep(0.05)
            c = wire.Conn(path / 'vtest', 'sync-wait-timeout')

            def create(value=0):
                c.send(SYNC_CREATE, [value, 0])
                return c.recv(SYNC_CREATE, 1)[0]

            def wait(sync, value, timeout_ms, flags=0):
                c.send(SYNC_WAIT, [flags, timeout_ms, sync, value & 0xffffffff, value >> 32])
                c.recv(SYNC_WAIT, 0)
                return c.recv_fd()

            a, b, d = create(), create(), create()
            fd = wait(a, 1, 0)
            check('zero-timeout poll of an unsignalled sync is not readable and not hung up', state(fd, 0.3) == 'pending')
            os.close(fd)
            fd = wait(a, 1, 0, FLAG_ANY)
            check('zero-timeout ANY poll of an unsignalled sync is pending', state(fd, 0.3) == 'pending')
            os.close(fd)
            fd = wait(a, 1, 50)
            check('a 50 ms wait that expires is not readable (no false "signalled")', state(fd, 0.5) == 'pending')
            # make the server sweep its waits after the deadline (another sync's value changes, a new wait is created): the expired wait
            # must still read as pending, not as a hang-up (VK_ERROR_DEVICE_LOST in the guest)
            c.send(SYNC_WRITE, [b, 7, 0])
            os.close(wait(b, 7, 0))
            check('after a server sweep the expired wait is still pending (not hung up)', state(fd, 0.3) == 'pending', state(fd, 0))
            os.close(fd)
            fds = [wait(a, 1, 0) for _ in range(5000)]
            check('5000 unready polls (more than the 4096 wait limit) all answered, connection alive', c.alive())
            check('every unready poll fd stays pending', all(state(f, 0) == 'pending' for f in fds[::500]))
            for f in fds:
                os.close(f)
            long = wait(a, 2, 0xffffffff)
            check('an infinite wait for value 2 is pending', state(long, 0.1) == 'pending')
            c.send(SYNC_WRITE, [a, 1, 0])
            fd = wait(a, 1, 0)
            check('zero-timeout poll after the value is reached is readable', state(fd, 0.3) == 'signalled')
            os.close(fd)
            check('the infinite wait for value 2 is still pending at value 1', state(long, 0.1) == 'pending')
            fd = wait(d, 1, 0, FLAG_ANY)   # ANY over one unready sync
            check('ANY poll of the other, unsignalled sync is pending', state(fd, 0.2) == 'pending')
            os.close(fd)
            c.send(SYNC_WRITE, [a, 2, 0])
            check('the infinite wait becomes readable when value 2 is written', state(long, 1.0) == 'signalled')
            os.close(long)
            check('connection alive at the end', c.alive())
            c.s.close()
        finally:
            server.terminate()
            try:
                server.wait(10)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
    print('VTEST_SYNC_WAIT_TIMEOUT_RESULT', 'FAIL' if failures else 'PASS')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
