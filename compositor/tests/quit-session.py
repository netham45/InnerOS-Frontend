#!/usr/bin/env python3
"""End-to-end Quit path of a headless compositor with a fake guest session (host tier).

Keys are typed through a virtual keyboard (keys-client); the "guest" is a set of shell commands that write a trace file
(src/session_cmd.c), the "manager" a socket. Covers the quit prompt, signals, and guest self-poweroff.
"""
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
BUILD = ROOT / 'build/host'
if os.environ.get('PS5WL_BUILD_ENV') != '1':
    raise SystemExit('Run compositor/tests/quit-session.sh through env/run')

EVDEV_ESC, EVDEV_ENTER, EVDEV_BACKSPACE, EVDEV_F, EVDEV_M = 1, 28, 14, 33, 50
ALT, CTRL = 8, 4

failures = []


def check(cond, what):
    print(('PASS ' if cond else 'FAIL ') + what)
    if not cond:
        failures.append(what)


class Compositor:
    def __init__(self, name, session, never_stops=False, log_wait_ms=0, extra_env=None):
        self.dir = tempfile.mkdtemp(prefix='quit-', dir=BUILD)
        self.trace = Path(self.dir) / 'trace'
        self.stopped = Path(self.dir) / 'stopped'
        self.result = Path(self.dir) / 'result.json'
        self.socket_dir = Path(self.dir) / 'sock'
        self.name = name
        self.env = dict(os.environ, XDG_RUNTIME_DIR=self.dir, WAYLAND_DISPLAY=name, WLR_RENDERER='pixman',
                        LD_LIBRARY_PATH=str(BUILD / 'sysroot/lib'),
                        XKB_CONFIG_ROOT=str(BUILD / 'sysroot/share/xkeyboard-config-2'))
        for key in [k for k in self.env if k.startswith('PS5WL_SESSION_')]:
            del self.env[key]
        self.env.pop('PS5WL_RUNTIME_DIR', None)
        self.env.pop('PS5WL_LOG_WAIT_MS', None)
        t = self.trace
        if session:
            stop = self.stopped
            self.env.update({
                'PS5WL_SESSION_ATTACH_CMD': f'echo attach >> {t}',
                'PS5WL_SESSION_BOOT_CMD': f'echo boot >> {t}',
                'PS5WL_SESSION_POWER_CMD': f'echo power >> {t}' + ('' if never_stops else f'; (sleep 0.3; touch {stop}) &'),
                'PS5WL_SESSION_STATE_CMD': f'[ -e {stop} ] && exit 1 || exit 0',
                'PS5WL_SESSION_HALT_CMD': f'echo halt:$PS5WL_HALT_TIMEOUT_MS >> {t}',
                'PS5WL_SESSION_DETACH_CMD': f'echo detach >> {t}',
            })
            conf = Path(self.dir) / 'session.conf'
            conf.write_text(f'result.path={self.result}\nsock.dir={self.socket_dir}\n')
            self.env.update(PS5WL_SESSION_CONFIG=str(conf), XDG_RUNTIME_DIR=str(self.socket_dir))
            if log_wait_ms:
                self.env['PS5WL_LOG_WAIT_MS'] = str(log_wait_ms)
        self.env.update(extra_env or {})
        self.log = tempfile.TemporaryFile(mode='w+')
        started_at = time.monotonic()
        self.proc = subprocess.Popen([str(BUILD / 'compositor/ps5wl'), '-b', 'headless', '-d', name], env=self.env,
                                     stdout=self.log, stderr=self.log)
        deadline = time.monotonic() + 10
        while not (Path(self.env['XDG_RUNTIME_DIR']) / name).exists() or (session and 'boot' not in self.trace_lines()):
            if self.proc.poll() is not None or time.monotonic() >= deadline:
                raise RuntimeError('compositor did not start: ' + self.logtext())
            time.sleep(0.05)
        self.startup_seconds = time.monotonic() - started_at

    def keys(self, *steps):
        subprocess.run([str(BUILD / 'compositor/keys-client'), *steps], env=self.env, check=True, timeout=20)

    def screen(self):
        picture = Path(self.dir) / 'screen.ppm'
        subprocess.run([str(BUILD / 'compositor/screen-capture'), str(picture)], env=self.env, check=True, timeout=20)
        return picture.read_bytes()

    def logtext(self):
        self.log.seek(0)
        return self.log.read()

    def trace_lines(self):
        return self.trace.read_text().split() if self.trace.exists() else []

    def wait_exit(self, timeout):
        try:
            return self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            return None

    def stop(self):
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()
        self.log.close()
        shutil.rmtree(self.dir)


def wait_for(cond, timeout=5.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if cond():
            return True
        time.sleep(0.05)
    return cond()


def alt_esc():
    return ['mods:%d' % ALT, 'sleep:50', 'tap:%d' % EVDEV_ESC, 'sleep:50', 'mods:0', 'sleep:100']


# 1. Alt+Esc shows the prompt; Escape cancels it: nothing happens, the compositor keeps running.
c = Compositor('qs-cancel', session=True)
try:
    c.keys(*alt_esc())
    check(wait_for(lambda: 'quit prompt shown' in c.logtext()), 'cancel: Alt+Esc shows the prompt')
    check(c.wait_exit(0.5) is None, 'cancel: the compositor is still running while the prompt is up')
    c.keys('tap:%d' % EVDEV_ESC, 'sleep:100')
    check(wait_for(lambda: 'quit prompt cancelled' in c.logtext()), 'cancel: Escape cancels')
    check(c.wait_exit(1.0) is None, 'cancel: the compositor is still running')
    check(c.trace_lines() == ['attach', 'boot'], 'cancel: the guest was not touched (%s)' % c.trace_lines())
    # a key that is neither answer does nothing and the prompt stays modal
    c.keys(*alt_esc())
    check(wait_for(lambda: c.logtext().count('quit prompt shown') == 2), 'cancel: Alt+Esc shows the prompt again')
    c.keys('tap:30', 'sleep:100')       # 'a'
    check('quit prompt cancelled' in c.logtext() and c.logtext().count('quit prompt cancelled') == 1, "cancel: 'a' answers nothing")
    check(c.wait_exit(0.5) is None and c.trace_lines() == ['attach', 'boot'], "cancel: 'a' leaves everything as it was")
finally:
    c.stop()

# 2. Alt+Esc then Enter: the orderly session end (power button, guest stops, HALT, DETACH), then the compositor exits 0.
c = Compositor('qs-confirm', session=True)
try:
    c.keys(*alt_esc())
    check(wait_for(lambda: 'quit prompt shown' in c.logtext()), 'confirm: Alt+Esc shows the prompt')
    c.keys('tap:%d' % EVDEV_ENTER, 'sleep:100')
    status = c.wait_exit(15)
    check(status == 0, 'confirm: the compositor exits 0 (status %r)' % status)
    check(c.trace_lines() == ['attach', 'boot', 'power', 'halt:3000', 'detach'],
          'confirm: guest order attach,boot,power,halt,detach (%s)' % c.trace_lines())
    check('guest session ended (clean)' in c.logtext(), 'confirm: the session ended clean')
finally:
    c.stop()

# 3. Ctrl+Alt+Backspace is the same Quit, also through the prompt.
c = Compositor('qs-cab', session=True)
try:
    c.keys('mods:%d' % (CTRL | ALT), 'sleep:50', 'tap:%d' % EVDEV_BACKSPACE, 'sleep:50', 'mods:0', 'sleep:100')
    check(wait_for(lambda: 'quit prompt shown' in c.logtext()), 'ctrl+alt+backspace shows the prompt')
    check(c.wait_exit(0.5) is None, 'ctrl+alt+backspace: no quit before the answer')
    c.keys('tap:21', 'sleep:100')       # 'y'
    check(c.wait_exit(15) == 0, "ctrl+alt+backspace: 'y' confirms and the compositor exits 0")
    check(c.trace_lines() == ['attach', 'boot', 'power', 'halt:3000', 'detach'], 'ctrl+alt+backspace: orderly session end')
finally:
    c.stop()

# 4. SIGTERM is a deliberate request from outside: no prompt, the same orderly end.
c = Compositor('qs-term', session=True)
try:
    c.proc.send_signal(signal.SIGTERM)
    check(c.wait_exit(15) == 0, 'SIGTERM: the compositor exits 0')
    check(c.trace_lines() == ['attach', 'boot', 'power', 'halt:3000', 'detach'], 'SIGTERM: orderly session end (%s)' % c.trace_lines())
finally:
    c.stop()

# 5. No timer and no repeated-SIGTERM escalation: during a shutdown the prompt is the same one, and all of its choices work.
c = Compositor('qs-force', session=True, never_stops=True)
try:
    desktop = c.screen()
    c.keys(*alt_esc())
    prompt = c.screen()
    check(prompt != desktop, 'force: the prompt is on the screen')
    c.keys('tap:%d' % EVDEV_ESC, 'sleep:100')
    check(c.screen() == desktop, 'force: and gone after Escape')
    c.proc.send_signal(signal.SIGTERM)
    check(wait_for(lambda: 'power' in c.trace_lines()), 'force: SIGTERM sends the power button')
    c.proc.send_signal(signal.SIGTERM)
    check(c.wait_exit(1.0) is None and c.trace_lines() == ['attach', 'boot', 'power', 'power'],
          'force: a repeated SIGTERM presses the power button again and cannot force off')
    c.keys(*alt_esc())
    check(wait_for(lambda: 'quit prompt shown' in c.logtext()), 'force: prompt reopens during shutdown')
    check(c.screen() == prompt, 'force: the prompt is the same during shutdown')
    c.keys('tap:%d' % EVDEV_ENTER, 'sleep:100')
    check(c.wait_exit(0.5) is None and c.trace_lines() == ['attach', 'boot', 'power', 'power', 'power'],
          'force: Shut down presses the power button again and cannot force off')
    c.keys(*alt_esc())
    check(c.screen() == prompt, 'force: the prompt is the same after Shut down')
    c.keys('tap:%d' % EVDEV_ESC, 'sleep:100')
    check(c.wait_exit(0.5) is None, 'force: cancel leaves the guest running')
    c.keys(*alt_esc())
    c.keys('tap:%d' % EVDEV_F, 'sleep:100')
    check(c.wait_exit(10) == 0, 'force: f explicitly ends the guest')
    check(c.trace_lines() == ['attach', 'boot', 'power', 'power', 'power', 'halt:3000', 'detach'], 'force: HALT then DETACH (%s)' % c.trace_lines())
    check(json.loads(c.result.read_text())['last_session']['reason'] == 'forced',
          'force: result records explicit Force off')
finally:
    c.stop()

# Force off directly from the first Quit prompt skips the power button.
c = Compositor('qs-direct-force', session=True, never_stops=True)
try:
    c.keys(*alt_esc())
    c.keys('tap:%d' % EVDEV_F, 'sleep:100')
    check(c.wait_exit(10) == 0, 'direct Force off: compositor exits')
    check(c.trace_lines() == ['attach', 'boot', 'halt:3000', 'detach'], 'direct Force off: no power key')
finally:
    c.stop()

# M asks the manager for its page, before and during a shutdown, and leaves the guest alone.
manager = socket.create_server(('127.0.0.1', 0))
manager.settimeout(5)
c = Compositor('qs-manager', session=True, never_stops=True, extra_env={'PS5WL_TEST_MANAGER_PORT': str(manager.getsockname()[1])})


def asked():
    """The one request the manager got, whole."""
    with manager.accept()[0] as conn, conn.makefile('rb') as f:
        conn.settimeout(5)
        return f.read()


try:
    desktop = c.screen()
    expected = b'POST /api/open HTTP/1.1\r\nHost: 127.0.0.1:9640\r\nX-InnerOS: 1\r\nContent-Length: 0\r\nConnection: close\r\n\r\n'
    c.keys('mods:%d' % (CTRL | ALT), 'sleep:50', 'tap:%d' % EVDEV_BACKSPACE, 'sleep:50', 'mods:0', 'sleep:100')
    check(c.screen() != desktop, 'manager: the prompt is on the screen')
    c.keys('tap:%d' % EVDEV_M, 'sleep:100')
    check(asked() == expected, 'manager: m asks the manager for its page')
    check(c.screen() == desktop, 'manager: the prompt is gone')
    check(c.wait_exit(0.5) is None and c.trace_lines() == ['attach', 'boot'], 'manager: the guest goes on (%s)' % c.trace_lines())
    c.proc.send_signal(signal.SIGTERM)
    check(wait_for(lambda: 'power' in c.trace_lines()), 'manager: the guest is asked to shut down')
    c.keys(*alt_esc())
    c.keys('tap:%d' % EVDEV_M, 'sleep:100')
    check(asked() == expected, 'manager: and again during a shutdown')
    manager.close()
    c.keys(*alt_esc())
    prompt = c.screen()
    c.keys('tap:%d' % EVDEV_M, 'sleep:100')
    check(c.screen() == prompt != desktop, 'manager: without a manager the prompt stays')
    check(c.wait_exit(0.5) is None and c.trace_lines() == ['attach', 'boot', 'power'], 'manager: the guest was not touched (%s)' % c.trace_lines())
finally:
    c.stop()
    manager.close()

# 6. No session configured: a plain compositor; the prompt asks about exiting and Enter ends it.
c = Compositor('qs-plain', session=False)
try:
    c.keys(*alt_esc())
    check(wait_for(lambda: 'quit prompt shown' in c.logtext()), 'plain: Alt+Esc shows the prompt')
    c.keys('tap:%d' % EVDEV_ENTER, 'sleep:100')
    check(c.wait_exit(10) == 0, 'plain: Enter exits the compositor with status 0')
    check(not c.trace.exists(), 'plain: no guest ops')
finally:
    c.stop()

# 7. SIGUSR1 sent to a RUNNING session must not send a power button.
c = Compositor('qs-usr1', session=True, never_stops=True)
try:
    c.proc.send_signal(signal.SIGUSR1)
    check(c.wait_exit(3) == 0, 'SIGUSR1: exits without a guest poweroff wait')
    check(c.trace_lines() == ['attach', 'boot', 'halt:3000', 'detach'], 'SIGUSR1: no power button')
    result = json.loads(c.result.read_text())['last_session']
    check(result == dict(clean=True, halt_errno=0, reason='forced', donated_mib=0, boot_mib=0,
                         boot_errno=0, boot_error=''),
          'SIGUSR1: result has no BOOT failure')
finally:
    c.stop()

# 8. A guest that stops by itself takes the same HALT/detach path.
c = Compositor('qs-guest-poweroff', session=True, never_stops=True, log_wait_ms=250)
try:
    check(c.startup_seconds >= 0.24, 'PS5WL_LOG_WAIT_MS delays BOOT')
    c.stopped.touch()
    check(c.wait_exit(3) == 0, 'guest poweroff: compositor exits without a signal')
    check(c.trace_lines() == ['attach', 'boot', 'halt:3000', 'detach'], 'guest poweroff: no power button')
    result = json.loads(c.result.read_text())['last_session']
    check(result['clean'] and result['reason'] == 'guest_poweroff', 'guest poweroff: result is clean')
finally:
    c.stop()

# 9. The wlroots thread is stuck for 8 s (as it is in a wedged GPU call): the session thread still serves SIGTERM (power button, the guest stops,
# HALT, DETACH) and, when the wlroots thread does not answer the terminate request, ends the process itself instead of waiting for it.
STALL_MS = 8000
c = Compositor('qs-stalled', session=True, extra_env={'PS5WL_TEST_MAIN_STALL_MS': str(STALL_MS), 'PS5WL_TEST_WLROOTS_ACK_MS': '1500'})
try:
    check(wait_for(lambda: 'the wlroots thread stalls' in c.logtext(), 5), 'stalled: the wlroots thread is stuck')
    stalled_at = time.monotonic()
    c.proc.send_signal(signal.SIGTERM)
    check(wait_for(lambda: c.trace_lines()[-2:] == ['halt:3000', 'detach'], 3), 'stalled: SIGTERM ran the power button, HALT and DETACH while it was stuck (%s)' % c.trace_lines())
    check(c.trace_lines() == ['attach', 'boot', 'power', 'halt:3000', 'detach'], 'stalled: orderly guest end (%s)' % c.trace_lines())
    served = time.monotonic() - stalled_at
    check(served < 4, 'stalled: served in %.2f s' % served)
    check('the wlroots thread is back' not in c.logtext(), 'stalled: the wlroots thread is still stuck')
    status = c.wait_exit(6)
    ended = time.monotonic() - stalled_at
    check(status == 1, 'stalled: the session thread ended the process (status %r)' % status)
    check(ended < STALL_MS / 1000 - 1, 'stalled: the process ended after %.2f s, well before the stall (%.0f s) did' % (ended, STALL_MS / 1000))
    check('did not answer the terminate request' in c.logtext(), 'stalled: the exit is logged')
    check(json.loads(c.result.read_text())['last_session']['clean'], 'stalled: the result was written, clean')
finally:
    c.stop()

# 10. The same stall with a responsive thread afterwards: nothing is ended behind its back (ack time longer than the stall).
c = Compositor('qs-slow', session=True, extra_env={'PS5WL_TEST_MAIN_STALL_MS': '1500', 'PS5WL_TEST_WLROOTS_ACK_MS': '6000'})
try:
    check(wait_for(lambda: 'the wlroots thread stalls' in c.logtext(), 5), 'slow: the wlroots thread is stuck')
    c.proc.send_signal(signal.SIGTERM)
    check(wait_for(lambda: c.trace_lines()[-2:] == ['halt:3000', 'detach'], 3), 'slow: SIGTERM served while stuck')
    check(c.wait_exit(8) == 0, 'slow: once the wlroots thread is back the compositor leaves through its normal teardown (status 0)')
    check('did not answer the terminate request' not in c.logtext(), 'slow: no forced exit')
finally:
    c.stop()

if failures:
    raise SystemExit('%d failures: %s' % (len(failures), '; '.join(failures)))
print('Quit path passed')
