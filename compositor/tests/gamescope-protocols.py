#!/usr/bin/env python3
"""Headless ps5wl + the gamescope-protocols client: wp_presentation, zwp_relative_pointer_manager_v1 and zwp_pointer_constraints_v1 as nested gamescope needs them."""
import os
from pathlib import Path
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
BUILD = ROOT / 'build/host'
if os.environ.get('PS5WL_BUILD_ENV') != '1':
    raise SystemExit('Run compositor/tests/gamescope-protocols.sh through env/run')
with tempfile.TemporaryDirectory(prefix='gsp-', dir=BUILD) as runtime:
    env = dict(os.environ, XDG_RUNTIME_DIR=runtime, WAYLAND_DISPLAY='ps5wl-gsp', WLR_RENDERER='pixman',
               LD_LIBRARY_PATH=str(BUILD / 'sysroot/lib'), XKB_CONFIG_ROOT=str(BUILD / 'sysroot/share/xkeyboard-config-2'))
    with tempfile.TemporaryFile(mode='w+') as log:
        server = subprocess.Popen([str(BUILD / 'compositor/ps5wl'), '-b', 'headless', '-d', env['WAYLAND_DISPLAY']], env=env, stdout=log, stderr=log)
        try:
            deadline = time.monotonic() + 10
            while not (Path(runtime) / env['WAYLAND_DISPLAY']).exists():
                if server.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError('compositor did not start')
                time.sleep(0.05)
            time.sleep(1)
            client = subprocess.run([str(BUILD / 'compositor/gamescope-protocols')], env=env, capture_output=True, text=True, timeout=60)
            print(client.stdout, end='')
            if client.stderr:
                print(client.stderr, end='')
        finally:
            if server.poll() is None:
                server.terminate()
            try:
                server.wait(timeout=5)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
    if client.returncode != 0:
        log.seek(0)
        print(log.read()[-3000:])
        raise SystemExit('gamescope-protocols client failed: %d' % client.returncode)
print('gamescope protocols passed')
