#!/usr/bin/env python3
"""Headless compositor + embedded PA, real unix/TCP clients and active teardown."""
import argparse
import math
import os
from pathlib import Path
import socket
import shlex
import struct
import subprocess
import tempfile
import time
import wave

ROOT = Path(__file__).resolve().parents[1]
BASE = ROOT / 'build/host'
if os.environ.get('PS5WL_BUILD_ENV') != '1':
    raise SystemExit('Run env/run python3 audio/test-host.py [--sanitize]')
parser = argparse.ArgumentParser()
parser.add_argument('--sanitize', action='store_true')
args = parser.parse_args()
BUILD = BASE / ('compositor-sanitize' if args.sanitize else 'compositor')
PREFIX = BASE / ('pulse-sanitize/sysroot' if args.sanitize else 'sysroot')
BIN = PREFIX / 'bin'


def wait_for(predicate, process, log, seconds=5):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise AssertionError(log.read_text())
        if predicate():
            return
        time.sleep(.01)
    raise AssertionError('readiness timeout: ' + log.read_text())


def client(env, *command):
    return subprocess.check_output([str(BIN / command[0]), *command[1:]],
                                   env=env, text=True, stderr=subprocess.STDOUT, timeout=10)


def protocol_test():
    with tempfile.TemporaryDirectory(prefix='ps5wl-embedded-') as tmp:
        tmp = Path(tmp)
        env = dict(os.environ, HOME=str(tmp), XDG_RUNTIME_DIR=str(tmp),
                   PULSE_RUNTIME_PATH=str(tmp), PULSE_STATE_PATH=str(tmp / 'state'),
                   PULSE_SERVER='unix:' + str(tmp / 'native'),
                   WLR_RENDERER='pixman', LD_LIBRARY_PATH=str(BASE / 'sysroot/lib'),
                   XKB_CONFIG_ROOT=str(BASE / 'sysroot/share/xkeyboard-config-2'),
                   ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',
                   UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
        wav = tmp / 'tone.wav'
        with wave.open(str(wav), 'wb') as output:
            output.setparams((2, 2, 48000, 0, 'NONE', 'not compressed'))
            output.writeframes(b''.join(struct.pack('<hh', v, v) for i in range(12000)
                                        for v in [int(4000 * math.sin(2 * math.pi * 440 * i / 48000))]))
        log = BUILD / 'acceptance-embedded-audio.log'
        with log.open('w') as capture:
            server = subprocess.Popen([str(BUILD / 'ps5wl'), '-b', 'headless', '-d', 'audio-test'],
                                      env=env, stdout=capture, stderr=subprocess.STDOUT)
            playback = None
            try:
                wait_for(lambda: 'embedded PulseAudio 17.0 ready' in log.read_text(), server, log)
                assert f'ready pid={server.pid} ' in log.read_text(), log.read_text()
                children = [p.read_text().strip() for p in (Path('/proc') / str(server.pid) / 'task').glob('*/children')]
                assert not any(children), children
                for address in ['unix:' + str(tmp / 'native'), 'tcp:127.0.0.1:4713']:
                    client_env = dict(env, PULSE_SERVER=address)
                    info = client(client_env, 'pactl', 'info')
                    assert 'Server Name: pulseaudio' in info and 'Default Sink: ps5' in info, info
                    client(client_env, 'paplay', str(wav))
                    print(f'PASS embedded pid={server.pid} {address}: pactl info + paplay', flush=True)
                # Stop the compositor, not PA, while a real native stream is running.
                playback = subprocess.Popen([str(BIN / 'paplay'), '--raw', '--rate=48000', '--channels=2',
                                             '--format=s16le', '/dev/zero'], env=env,
                                            stdout=capture, stderr=subprocess.STDOUT)
                wait_for(lambda: bool(client(env, 'pactl', 'list', 'short', 'sink-inputs').strip()), server, log)
                started = time.monotonic()
                server.terminate()
                assert server.wait(timeout=2) == 0, log.read_text()
                elapsed = time.monotonic() - started
                assert elapsed < 1, elapsed
                playback.wait(timeout=2)
                assert not (tmp / 'native').exists()
                assert 'embedded PulseAudio exited rc=0' in log.read_text(), log.read_text()
                assert 'shutdown deadline' not in log.read_text(), log.read_text()
                print(f'PASS active-stream compositor shutdown {elapsed:.3f}s; socket removed; worker clean', flush=True)
            finally:
                for process in [playback, server]:
                    if process is not None and process.poll() is None:
                        process.kill()
                        process.wait()
        text = log.read_text()
        assert 'AddressSanitizer' not in text and 'runtime error:' not in text and 'LeakSanitizer' not in text, text
        print('PASS sanitizer diagnostics clean; no child process; evidence:', log, flush=True)


def startup_stop_test():
    for cycle in range(3):
        with tempfile.TemporaryDirectory(prefix='ps5wl-audio-stop-') as tmp:
            env = dict(os.environ, HOME=tmp, XDG_RUNTIME_DIR=tmp, PULSE_RUNTIME_PATH=tmp,
                       PULSE_STATE_PATH=tmp + '/state', LD_LIBRARY_PATH=str(BASE / 'sysroot/lib'),
                       ASAN_OPTIONS='detect_leaks=1:abort_on_error=1', UBSAN_OPTIONS='halt_on_error=1')
            log = BUILD / f'acceptance-early-stop-{cycle}.log'
            with log.open('w') as capture:
                server = subprocess.Popen([str(BUILD / 'ps5wl'), '-b', 'headless', '-d', 'early-stop'],
                                          env=env, stdout=capture, stderr=subprocess.STDOUT)
                try:
                    wait_for(lambda: (Path(tmp) / 'early-stop').exists(), server, log)
                    started = time.monotonic()
                    server.terminate()
                    assert server.wait(timeout=2) == 0, log.read_text()
                    assert time.monotonic() - started < 1
                finally:
                    if server.poll() is None:
                        server.kill()
                        server.wait()
            text = log.read_text()
            assert 'AddressSanitizer' not in text and 'runtime error:' not in text and 'LeakSanitizer' not in text, text
    print('PASS three immediate-startup shutdown cycles', flush=True)


def sink_lifecycle_test():
    pulse = BASE / ('pulseaudio-sanitize' if args.sanitize else 'pulseaudio')
    source = BASE / 'sources/pulseaudio-17.0'
    env = dict(os.environ, PKG_CONFIG_PATH=str(PREFIX / 'lib/pkgconfig'),
               ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    flags = shlex.split(subprocess.check_output(
        ['pkg-config', '--static', '--libs', 'ps5wl-pulse'], env=env, text=True))
    includes = [f'-I{p}' for p in [pulse, source / 'src', PREFIX / 'include',
                                  ROOT / 'compositor/src/audio']]
    common = ['clang', '-g', '-O1', '-DHAVE_CONFIG_H', '-D_POSIX_C_SOURCE=200809L', *includes]
    if args.sanitize:
        common += ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']
    obj = pulse / 'test-direct-sink.o'
    subprocess.run([*common, '-DPA_MODULE_NAME=module_ps5_sink', '-c',
                    str(ROOT / 'audio/module-ps5-sink.c'), '-o', str(obj)], check=True)
    executable = pulse / 'test-direct-lifecycle'
    subprocess.run([*common, str(ROOT / 'audio/test-audio-lifecycle.c'),
                    str(ROOT / 'compositor/src/audio/audio.c'), str(obj),
                    '-Wl,--start-group', *flags, '-Wl,--end-group', '-o', str(executable)], check=True)
    with tempfile.TemporaryDirectory(prefix='ps5wl-direct-sink-') as tmp:
        env.update(HOME=tmp, PULSE_RUNTIME_PATH=tmp, PULSE_STATE_PATH=tmp + '/state')
        log = pulse / 'acceptance-direct-lifecycle.log'
        with log.open('w') as capture:
            for command in [[str(executable)], [str(executable), 'blocked']]:
                result = subprocess.run(command, env=env, stdout=capture, stderr=subprocess.STDOUT, timeout=5)
                assert result.returncode == 0, log.read_text()
        print(log.read_text(), end='', flush=True)
        assert 'AddressSanitizer' not in log.read_text() and 'runtime error:' not in log.read_text()


sink_lifecycle_test()
protocol_test()
startup_stop_test()
