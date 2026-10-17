#!/usr/bin/env python3
"""Exercise upstream and builtin-module PA with real native-protocol playback."""
import math
import os
from pathlib import Path
import socket
import struct
import subprocess
import tempfile
import time
import wave

ROOT = Path(__file__).resolve().parents[1]
PREFIX = ROOT / 'build/host/sysroot'
BIN = PREFIX / 'bin'
BUILD = ROOT / 'build/host/pulseaudio'
SOURCE = ROOT / 'build/host/sources/pulseaudio-17.0'
if os.environ.get('PS5WL_BUILD_ENV') != '1':
    raise SystemExit('Run env/run python3 audio/test-host.py')


def protocol_test(builtin=False):
    with tempfile.TemporaryDirectory(prefix='ps5wl-pulse-') as tmp:
        tmp = Path(tmp)
        runtime = tmp / 'runtime'
        runtime.mkdir(mode=0o700)
        env = dict(os.environ, HOME=str(tmp), XDG_RUNTIME_DIR=str(runtime),
                   PULSE_STATE_PATH=str(tmp / 'state'), PULSE_RUNTIME_PATH=str(runtime),
                   LD_LIBRARY_PATH=':'.join(str(PREFIX / p) for p in ['lib', 'lib/pulseaudio', 'lib/pulseaudio/modules']))
        with socket.socket() as reserve:
            reserve.bind(('127.0.0.1', 0))
            port = reserve.getsockname()[1]
        script = tmp / 'default.pa'
        script.write_text('load-module module-null-sink sink_name=ps5-test rate=48000 channels=2\n'
                          f'load-module module-native-protocol-unix socket={runtime}/native auth-anonymous=1\n'
                          f'load-module module-native-protocol-tcp listen=127.0.0.1 port={port} auth-anonymous=1\n'
                          'set-default-sink ps5-test\n')
        wav = tmp / 'tone.wav'
        with wave.open(str(wav), 'wb') as output:
            output.setparams((2, 2, 48000, 0, 'NONE', 'not compressed'))
            output.writeframes(b''.join(struct.pack('<hh', v, v) for i in range(24000)
                                        for v in [int(4000 * math.sin(2 * math.pi * 440 * i / 48000))]))
        mode = 'builtins' if builtin else 'upstream'
        log = BUILD / ('acceptance-' + mode + '.log')
        command = ([str(BUILD / 'test-builtins'), str(runtime / 'native'), str(port)] if builtin else
                   [str(BIN / 'pulseaudio'), '--daemonize=no', '--use-pid-file=no', '--exit-idle-time=-1',
                    '--log-level=info', '-n', '-F', str(script)])
        with log.open('w') as capture:
            daemon = subprocess.Popen(command, env=env, stdout=capture, stderr=subprocess.STDOUT)
            try:
                for _ in range(100):
                    if (runtime / 'native').exists():
                        break
                    if daemon.poll() is not None:
                        raise RuntimeError('PA exited: ' + log.read_text())
                    time.sleep(.05)
                for server in ['unix:' + str(runtime / 'native'), f'tcp:127.0.0.1:{port}']:
                    client_env = dict(env, PULSE_SERVER=server)
                    info = subprocess.check_output([str(BIN / 'pactl'), 'info'], env=client_env, text=True, timeout=10)
                    assert 'Server Name: pulseaudio' in info, info
                    assert 'Default Sink: ps5-test' in info, info
                    subprocess.run([str(BIN / 'paplay'), str(wav)], env=client_env, check=True, timeout=10)
                    print(f'PASS {mode} {server}: pactl info, paplay 48000Hz stereo PCM', flush=True)
            finally:
                daemon.terminate()
                daemon.wait(timeout=10)
        print('Server evidence:', log, flush=True)


def compile_builtins():
    includes = ['-I' + str(p) for p in [BUILD, SOURCE / 'src', PREFIX / 'include']]
    subprocess.run(['cc', '-O2', '-fPIC', '-DHAVE_CONFIG_H', '-DPA_MODULE_NAME=module_ps5_sink',
                    *includes, '-c', str(SOURCE / 'src/modules/module-null-sink.c'),
                    '-o', str(BUILD / 'test-null.o')], check=True)
    objects = [BUILD / 'test-null.o']
    for module, filename in [('native-protocol-unix', 'protocol-stub'), ('native-protocol-tcp', 'protocol-stub'),
                             ('suspend-on-idle', 'suspend-on-idle')]:
        objects.append(BUILD / f'src/modules/module-{module}.so.p/module-{filename}.c.o')
    subprocess.run(['cc', '-g', *includes, str(ROOT / 'audio/test-builtins.c'), str(ROOT / 'audio/builtins.c'),
                    *map(str, objects), *['-L' + str(PREFIX / p) for p in ['lib', 'lib/pulseaudio', 'lib/pulseaudio/modules']],
                    '-lpulsecore-17.0', '-lprotocol-native', '-lpulse', '-lpulsecommon-17.0', '-lltdl', '-lm', '-pthread',
                    '-o', str(BUILD / 'test-builtins')], check=True)


def ring_test():
    executable = BUILD / 'test-ring'
    subprocess.run(['cc', '-std=c11', '-D_POSIX_C_SOURCE=200809L',
                    f'-DPS5WL_AUDIO_SOCKET="/tmp/ps5wl-audio-test-{os.getpid()}"',
                    '-I' + str(ROOT / 'audio'), '-I' + str(ROOT / 'compositor/src/audio'),
                    '-pthread', '-fsanitize=address,undefined', '-g',
                    str(ROOT / 'audio/test-ring.c'), str(ROOT / 'compositor/src/audio/audio.c'),
                    str(ROOT / 'compositor/src/audio/launch.c'), '-o', str(executable)], check=True)
    subprocess.run([str(executable)], check=True, timeout=10)


protocol_test()
compile_builtins()
protocol_test(builtin=True)
ring_test()
