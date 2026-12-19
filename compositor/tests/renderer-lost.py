#!/usr/bin/env python3
"""Host test: the compositor survives its own Vulkan device being lost (ps5wl.c server_renderer_lost).

The real compositor (tests/renderer-lost.c includes ps5wl.c) runs headless on the host-memory Vulkan renderer over lavapipe with the wl_shm demo client. renderer-lost-vk.c (LD_PRELOAD) makes
the first VkDevice answer VK_ERROR_DEVICE_LOST after N submissions, as a GPU reset does. Before the recovery existed the failed scene build ended the console compositor (and with it the Linux
guest); on the host the compositor went on with a dead renderer and stopped drawing.

  env/run compositor/tests/renderer-lost.sh          (builds the two test targets of compositor/meson.build first)

Scenarios (every one checks the log, the shim's counts and the compositor's exit):
  control   no loss: the client finishes, no recovery logged.
  recover   the first device lost after 40 submissions: a new renderer is made, the client finishes every frame (failed=0), a screencopy taken AFTER the loss shows the demo
            (its two checkerboard colours and title glyphs), the new device's submissions run (ok > 0, refused 0), the compositor ends cleanly on SIGTERM.
  recover-keep  the same with the lost renderer detached and kept alive (PS5WL_KEEP_LOST_RENDERER: the console's way, nothing of the lost device is destroyed).
  budget    every device lost after 10 submissions: three recoveries, then an unrecoverable loss: the guest is shut down through its power button (server_gpu_dead), it does not spin.
  queue-lost    the device and the process's queue lost and the winsys cannot recover the queue (PS5WL_TEST_QUEUE_LOST, the host's stand-in for ps5wl_radv_queue_lost()): no new renderer is made, graceful shutdown.
  queue-recovered   the same but the winsys recovers the queue (PS5WL_TEST_QUEUE_RECOVER, the stand-in for ps5wl_radv_queue_recover(), Mesa 0142): the renderer is replaced and the client finishes."""
import os
from pathlib import Path
import re
import shlex
import signal
import subprocess
import sys
import tempfile
import time
from collections import Counter

ROOT = Path(__file__).resolve().parents[2]
if os.environ.get('PS5WL_BUILD_ENV') != '1':
    os.execv(ROOT / 'env/run', [str(ROOT / 'env/run'), 'python3', __file__, *sys.argv[1:]])
BUILD = ROOT / 'build/host'
COMP = BUILD / 'compositor'
OUT = BUILD / 'renderer-lost'
OUT.mkdir(parents=True, exist_ok=True)
prefix = BUILD / 'sysroot'
env0 = dict(os.environ, PKG_CONFIG_PATH='', PKG_CONFIG_LIBDIR=f'{prefix}/lib/pkgconfig:{prefix}/share/pkgconfig',
            PATH=f'{prefix}/bin:' + os.environ['PATH'])
env0.pop('PKG_CONFIG_SYSROOT_DIR', None)


def run(*args, **kwargs):
    print('+', shlex.join(map(str, args)), flush=True)
    kwargs.setdefault('env', env0)
    return subprocess.run(list(map(str, args)), check=True, **kwargs)


run('ninja', '-C', COMP, 'renderer-lost-test', 'librenderer-lost-vk.so')
# the screencopy client of the Vulkan host test
protocol = ROOT / 'build/host/sources/wlroots-0.20.2/protocol/wlr-screencopy-unstable-v1.xml'
run(prefix / 'bin/wayland-scanner', 'client-header', protocol, OUT / 'wlr-screencopy-unstable-v1-client-protocol.h')
run(prefix / 'bin/wayland-scanner', 'private-code', protocol, OUT / 'screencopy-protocol.c')
client_flags = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'wayland-client'], env=env0, text=True)
run('clang', '-g', '-O1', '-I' + str(OUT), ROOT / 'compositor/tests/vulkan-host-capture.c', OUT / 'screencopy-protocol.c',
    '-o', OUT / 'capture', *shlex.split(client_flags), '-Wl,-rpath,' + str(prefix / 'lib'))


def scenario(name, after, devices, frames, capture=False, wait_exit=False, keep=False, queue_lost=False, term_after=None, extra_env=None):
    """One compositor run. Returns (log text, exit status, the demo capture or None). keep: the lost renderer is detached, not destroyed (the console's way). queue_lost: the process's
    GPU queue is lost for good (the host's stand-in for ps5wl_radv_gpu_retire_state() == -1)."""
    env = dict(os.environ, PKG_CONFIG_PATH='', LD_LIBRARY_PATH=str(prefix / 'lib'), PS5WL_NO_EXTERNAL_FD='true',
               XKB_CONFIG_ROOT=str(prefix / 'share/xkeyboard-config-2'), VK_ICD_FILENAMES='/usr/share/vulkan/icd.d/lvp_icd.json',
               WLR_BACKENDS='headless', WLR_RENDERER='vulkan', WLR_HEADLESS_OUTPUTS='1', WLR_SCENE_DISABLE_DIRECT_SCANOUT='1',
               LD_PRELOAD=str(COMP / 'librenderer-lost-vk.so'), RLOST_AFTER=str(after), RLOST_DEVICES=str(devices))
    if keep:
        env['PS5WL_KEEP_LOST_RENDERER'] = '1'
    if queue_lost:
        env['PS5WL_TEST_QUEUE_LOST'] = '1'
    env.update(extra_env or {})
    ppm = None
    with tempfile.TemporaryDirectory(prefix='ps5wl-rl-', dir=BUILD) as runtime:
        env.update(XDG_RUNTIME_DIR=runtime, WAYLAND_DISPLAY='rl-test')
        demo = BUILD / 'clients/ps5wl-demo'
        logpath = OUT / f'{name}.log'
        with logpath.open('w') as log:
            server = subprocess.Popen([str(COMP / 'renderer-lost-test'), '-d', 'rl-test', '-s', f'exec {shlex.quote(str(demo))} --frames {frames}'],
                                      env=env, stdout=log, stderr=log)
        try:
            deadline = time.monotonic() + 15
            while not (Path(runtime) / 'rl-test').exists():
                if server.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError(f'{name}: compositor failed before readiness; see {logpath}')
                time.sleep(0.02)
            if capture:
                # the capture is taken after the recovery: wait for it in the log, give the new renderer a moment
                deadline = time.monotonic() + 30
                while 'renderer replaced' not in logpath.read_text():
                    if server.poll() is not None or time.monotonic() >= deadline:
                        raise RuntimeError(f'{name}: no recovery in the log; see {logpath}')
                    time.sleep(0.05)
                time.sleep(0.7)
                assert server.poll() is None, f'{name}: the compositor died with the lost device'
                run(OUT / 'capture', OUT / f'{name}.ppm', env=dict(env, LD_PRELOAD=''), timeout=20)
                ppm = (OUT / f'{name}.ppm').read_bytes()
            if term_after is not None:
                time.sleep(term_after)
                server.send_signal(signal.SIGTERM)       # the user's Quit / the launcher's kill
            if wait_exit:
                server.wait(timeout=60)
            else:
                deadline = time.monotonic() + 40
                while 'client-exit' not in logpath.read_text():
                    if server.poll() is not None or time.monotonic() >= deadline:
                        raise RuntimeError(f'{name}: the client did not finish; see {logpath}')
                    time.sleep(0.05)
                assert server.poll() is None, f'{name}: the compositor died'
                server.send_signal(signal.SIGTERM)
                server.wait(timeout=15)
        finally:
            if server.poll() is None:
                server.kill()
                server.wait()
        status = server.returncode
    return logpath.read_text(), status, ppm


def counts(text, device):
    m = re.search(rf'device {device} submits ok=(\d+) refused=(\d+)', text)
    return (int(m.group(1)), int(m.group(2))) if m else None


# control: no loss at all
log, status, _ = scenario('control', 100000000, 1, 120)
assert status == 0, status
assert 'client-exit frames=120 failed=0' in log
assert 'renderer lost' not in log and 'renderer replaced' not in log
assert 'renderers_made=1' in log
assert 'ps5wl identity: launcher=unknown frontend=dev commit=- kernel=unknown blob=-' in log, 'the identity line is missing'
print('PASS control: no loss, no recovery')

# recover: the first device lost after 40 submissions; once with the lost renderer destroyed (host) and once detached and kept (the console's way)
for name, keep in (('recover', False), ('recover-keep', True)):
    log, status, ppm = scenario(name, 40, 1, 500, capture=True, keep=keep)
    assert status == 0, status
    assert 'renderer-lost-vk: device 1 lost (after 40 submissions)' in log
    assert log.count('renderer lost: VK_ERROR_DEVICE_LOST; replacing the renderer') == 1
    assert log.count('renderer replaced') == 1
    assert ('(the lost one is kept)' in log) == keep
    assert 'renderer-lost: renderer #2 made' in log and 'renderers_made=2' in log
    assert 'client-exit frames=500 failed=0' in log, 'the client lost frames'
    assert 'renderer recovery:' not in log, 'the recovery gave up'
    first, second = counts(log, 1), counts(log, 2)
    assert first and first[0] == 40 and first[1] >= 1, first
    assert second and second[0] > 100 and second[1] == 0, second       # the new device carries the frames, none refused
    assert ppm is not None
    header, pixels = ppm.split(b'\n255\n', 1)
    assert header == b'P6\n1280 720' and len(pixels) == 1280 * 720 * 3
    colors = Counter(zip(pixels[0::3], pixels[1::3], pixels[2::3]))
    assert colors[(24, 36, 50)] > 1000 and colors[(28, 41, 56)] > 1000 and colors[(118, 214, 255)] > 500, \
        'the capture taken after the recovery does not show the demo'
    print(f'PASS {name}: device 1 lost, renderer replaced, {second[0]} submissions on device 2 (0 refused), '
          f'capture after the loss shows the demo, client finished 500 frames failed=0, clean exit')

# budget: every device lost after 10 submissions: three recoveries, the fourth loss is an unrecoverable one: the guest is shut down gracefully (no session on the host: the compositor ends)
log, status, _ = scenario('budget', 10, 8, 100000, wait_exit=True)
assert status == 0, status
assert log.count('renderer replaced') == 3, log.count('renderer replaced')
assert 'GPU lost for good (the renderer was lost again and again): shutting the guest down; no more rendering' in log
assert 'renderers_made=4' in log
print('PASS budget: three recoveries, then a graceful shutdown (no spin)')

# queue-lost: the device is lost and so is the process's queue and the winsys cannot recover it: no new renderer is made, the guest is shut down gracefully, not killed
log, status, _ = scenario('queue-lost', 40, 1, 100000, wait_exit=True, queue_lost=True)
assert status == 0, status
assert 'renderer replaced' not in log
assert 'asking the winsys to recover it' in log
assert 'GPU lost for good (the process\'s GPU queue is lost and could not be recovered; no new device can submit): shutting the guest down' in log
assert 'renderers_made=1' in log
print('PASS queue-lost: recovery asked, refused: graceful shutdown, no process kill')

# queue-recovered: the same loss, the winsys recovers the queue (a new ring, the devices with unfinished work lost): the compositor makes its new renderer and carries on
log, status, _ = scenario('queue-recovered', 40, 1, 300, queue_lost=True, extra_env={'PS5WL_TEST_QUEUE_RECOVER': '1'})
assert status == 0, status
assert 'asking the winsys to recover it' in log and log.count('renderer replaced') == 1
assert 'could not be recovered' not in log and 'renderer recovery:' not in log     # (the closing SIGTERM finds the host's switch still saying lost: that bounded exit is not what is tested here)
assert 'client-exit frames=300 failed=0' in log and 'renderers_made=2' in log
print('PASS queue-recovered: the winsys recovered the queue, the renderer was replaced, the client finished')

# quit-lost: the queue is lost (nobody noticed: no frame failed) and the user quits. The guest's HALT never completes with a lost queue (gpud refuses to release its windows, pf186: "gpu retire proof still
# waiting" for 800 s, the compositor could not be quit or killed). Here the quit does not complete either (PS5WL_TEST_QUIT_HANGS): the compositor must still end by itself: power button, then Force off, then the end.
log, status, _ = scenario('quit-lost', 100000000, 1, 100000, wait_exit=True, queue_lost=True, term_after=1.0,
                          extra_env={'PS5WL_TEST_QUIT_HANGS': '1', 'PS5WL_TEST_GPU_DEAD_MS': '700'})
assert status == 0, status
assert 'GPU lost for good (quit requested while the GPU queue is lost: the guest\'s HALT cannot complete)' in log
assert 'the guest did not shut down' in log and 'Force off' in log and 'the guest did not stop; ending' in log
assert 'quit requested (force=1)' in log, 'Force off was not asked'
print('PASS quit-lost: a quit with a lost queue ends by itself (power button, Force off, end)')
