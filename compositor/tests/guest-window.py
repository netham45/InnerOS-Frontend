#!/usr/bin/env python3
"""The guest's display window gets keyboard focus without ever mapping (host tier, headless compositor + fake session).

With zero-copy presentation the guest's wl_surface never commits a wl_buffer (its frames reach the output through
ps5_zc_scanout images), so wlroots never maps its toplevel; focus was only ever given at map, so the guest received no keyboard
(or pointer) events at all.  Scenarios (clients: tests/guest-window-client.c, keys: tests/keys-client.c):
  guest window (app_id of the core, session present): kbd-enter, typed keys arrive, a second key burst arrives too
  other app, unmapped: no focus;  guest-named app but no session: no focus;  guest client gone and back: focus again
"""
import os
from pathlib import Path
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
BUILD = ROOT / 'build/host'
if os.environ.get('PS5WL_BUILD_ENV') != '1':
    raise SystemExit('Run compositor/tests/guest-window.sh through env/run')

failures = []


def check(cond, what):
    print(('PASS ' if cond else 'FAIL ') + what)
    if not cond:
        failures.append(what)


def wait_for(cond, timeout=5.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if cond():
            return True
        time.sleep(0.05)
    return cond()


class Compositor:
    def __init__(self, name, session):
        self.dir = tempfile.mkdtemp(prefix='gw-', dir=BUILD)
        self.env = dict(os.environ, XDG_RUNTIME_DIR=self.dir, WAYLAND_DISPLAY=name, WLR_RENDERER='pixman',
                        LD_LIBRARY_PATH=str(BUILD / 'sysroot/lib'),
                        XKB_CONFIG_ROOT=str(BUILD / 'sysroot/share/xkeyboard-config-2'))
        for key in [k for k in self.env if k.startswith('PS5WL_SESSION_')]:
            del self.env[key]
        if session:
            stop = Path(self.dir) / 'stopped'
            self.env.update({
                'PS5WL_SESSION_ATTACH_CMD': 'true', 'PS5WL_SESSION_BOOT_CMD': 'true', 'PS5WL_SESSION_POWER_CMD': 'true',
                'PS5WL_SESSION_STATE_CMD': f'[ -e {stop} ] && exit 1 || exit 0',
                'PS5WL_SESSION_HALT_CMD': 'true', 'PS5WL_SESSION_DETACH_CMD': 'true'})
        self.log = tempfile.TemporaryFile(mode='w+')
        self.proc = subprocess.Popen([str(BUILD / 'compositor/ps5wl'), '-b', 'headless', '-d', name], env=self.env,
                                     stdout=self.log, stderr=self.log)
        self.clients = []
        end = time.monotonic() + 10
        while not (Path(self.dir) / name).exists():
            if self.proc.poll() is not None or time.monotonic() >= end:
                raise RuntimeError('compositor did not start: ' + self.logtext())
            time.sleep(0.05)

    def hold_keyboard(self):
        """A keyboard that exists for the whole run (on the console the keyboards exist before the guest does)."""
        p = subprocess.Popen([str(BUILD / 'compositor/keys-client'), 'sleep:60000'], env=self.env)
        self.clients.append(p)
        time.sleep(0.5)

    def client(self, app_id):
        out = tempfile.TemporaryFile(mode='w+')
        p = subprocess.Popen([str(BUILD / 'compositor/guest-window-client'), app_id], env=self.env, stdout=out, stderr=subprocess.STDOUT)
        self.clients.append(p)
        return p, out

    @staticmethod
    def lines(out):
        out.seek(0)
        return out.read().split('\n')

    def keys(self, *steps):
        subprocess.run([str(BUILD / 'compositor/keys-client'), *steps], env=self.env, check=True, timeout=20)

    def pointer(self, *steps):
        subprocess.run([str(BUILD / 'compositor/pointer-client'), *steps], env=self.env, check=True, timeout=20)

    def logtext(self):
        self.log.seek(0)
        return self.log.read()

    def stop(self):
        for p in self.clients:
            if p.poll() is None:
                p.kill()
                p.wait()
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()


# 1. The guest window: adopted at its initial commit, keyboard focus, typed keys reach it.
c = Compositor('gw-guest', session=True)
try:
    c.hold_keyboard()
    p, out = c.client('org.lkl.display')
    check(wait_for(lambda: 'READY' in c.lines(out)), 'guest: configured, no buffer ever attached')
    check(wait_for(lambda: 'kbd-enter' in c.lines(out)), 'guest: gets keyboard focus without mapping')
    c.keys('tap:30', 'sleep:80', 'tap:48', 'sleep:200')       # a, b
    check(wait_for(lambda: c.lines(out).count('key 30 1') == 1 and 'key 30 0' in c.lines(out) and 'key 48 1' in c.lines(out)),
          'guest: typed keys arrive (%s)' % [l for l in c.lines(out) if l.startswith('key')])
    c.keys('press:30', 'sleep:80', 'release:30', 'sleep:200')
    check(wait_for(lambda: c.lines(out).count('key 30 1') == 2), 'guest: a second burst arrives too')
    check('guest window adopted' in c.logtext(), 'guest: the compositor logged the adoption')
    # pointer: the guest window gets wl_pointer.enter at adoption, then motion and buttons from the native pointer
    check('ptr-enter 960 540' in c.lines(out) or any(l.startswith('ptr-enter') for l in c.lines(out)), 'guest: pointer entered (%s)' % [l for l in c.lines(out) if l.startswith('ptr')])
    before = len([l for l in c.lines(out) if l.startswith('ptr-motion')])
    c.pointer('motion:10,5', 'sleep:50', 'motion:-3,2', 'sleep:100')
    check(wait_for(lambda: len([l for l in c.lines(out) if l.startswith('ptr-motion')]) >= before + 2),
          'guest: relative native motion reaches wl_pointer (%s)' % [l for l in c.lines(out) if l.startswith('ptr')])
    c.pointer('abs:500,250', 'sleep:100')
    check(wait_for(lambda: 'ptr-motion 640 180' in c.lines(out) or any(l.startswith('ptr-motion') and abs(int(l.split()[1]) - 640) <= 2 and abs(int(l.split()[2]) - 180) <= 2 for l in c.lines(out))),
          'guest: absolute native motion lands at the matching surface position (%s)' % [l for l in c.lines(out) if l.startswith('ptr-motion')][-2:])
    c.pointer('button:272:1', 'sleep:50', 'button:272:0', 'sleep:100')
    check(wait_for(lambda: 'ptr-button 272 1' in c.lines(out) and 'ptr-button 272 0' in c.lines(out)), 'guest: native button press and release reach wl_pointer')
    # 4. the client goes away and comes back: no crash, focus again
    p.kill(); p.wait()
    check(wait_for(lambda: True) and c.proc.poll() is None, 'guest client gone: the compositor survives its destroy')
    p2, out2 = c.client('org.lkl.display')
    check(wait_for(lambda: 'kbd-enter' in c.lines(out2)), 'guest client back: focus again (%s)' % c.lines(out2))
    c.keys('tap:30', 'sleep:200')
    check(wait_for(lambda: 'key 30 1' in c.lines(out2)), 'guest client back: keys arrive')
    check(c.proc.poll() is None, 'the compositor is still running')
finally:
    c.stop()

# 2. Some other unmapped app: nothing to adopt.
c = Compositor('gw-other', session=True)
try:
    c.hold_keyboard()
    p, out = c.client('some.other.app')
    check(wait_for(lambda: 'READY' in c.lines(out)), 'other: configured')
    time.sleep(0.5)
    c.keys('tap:30', 'sleep:200')
    check('kbd-enter' not in c.lines(out) and not [l for l in c.lines(out) if l.startswith('key')], 'other: an unmapped foreign window gets no focus')
finally:
    c.stop()

# 3. The guest's app id but no session: a plain compositor adopts nothing.
c = Compositor('gw-nosession', session=False)
try:
    c.hold_keyboard()
    p, out = c.client('org.lkl.display')
    check(wait_for(lambda: 'READY' in c.lines(out)), 'no session: configured')
    time.sleep(0.5)
    check('kbd-enter' not in c.lines(out), 'no session: no adoption')
finally:
    c.stop()

if failures:
    raise SystemExit('FAILED: ' + '; '.join(failures))
print('GUEST-WINDOW PASS')
