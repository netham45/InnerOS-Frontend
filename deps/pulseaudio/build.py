#!/usr/bin/env python3
"""Pinned host/PS5 PulseAudio build; run exclusively through env/run."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tarfile
import urllib.request

ROOT = Path(__file__).resolve().parents[2]
JOBS = os.environ.get('JOBS', '8')


def run(*args, cwd=None):
    print('+', ' '.join(map(str, args)), flush=True)
    subprocess.run(list(map(str, args)), cwd=cwd, check=True)


def main():
    if os.environ.get('PS5WL_BUILD_ENV') != '1':
        raise SystemExit('Use env/run python3 deps/pulseaudio/build.py host|ps5')
    parser = argparse.ArgumentParser()
    parser.add_argument('target', choices=['host', 'ps5'])
    parser.add_argument('--sanitize', action='store_true',
                        help='Instrument host PA with ASan/UBSan in an isolated prefix')
    args = parser.parse_args()
    if args.sanitize and args.target != 'host':
        parser.error('--sanitize is host-only')
    ps5 = args.target == 'ps5'
    profile = os.environ.get('PS5WL_PROFILE', '0')
    if profile not in ('0', '1'):
        parser.error('PS5WL_PROFILE must be 0 or 1')
    if profile == '1' and not ps5:
        parser.error('PS5WL_PROFILE=1 requires the ps5 target')
    base = ROOT / 'build' / args.target
    prefix = base / ('pulse-sanitize/sysroot' if args.sanitize else 'sysroot')
    cache = ROOT / '.cache/deps'
    cache.mkdir(parents=True, exist_ok=True)
    prefix.mkdir(parents=True, exist_ok=True)
    pins = {p['name']: p for p in json.loads((ROOT / 'deps/versions.lock.json').read_text())['dependencies']}
    os.environ.update(PKG_CONFIG_PATH='', PKG_CONFIG_LIBDIR=str(prefix / 'lib/pkgconfig'),
                      PATH=str(prefix / 'bin') + ':' + os.environ['PATH'])
    cc = str(ROOT / 'cross/bin/prospero-clang') if ps5 else 'cc'
    os.environ.update(CC=cc, CXX=str(ROOT / 'cross/bin/prospero-clang++') if ps5 else 'c++',
                      CFLAGS='-O2 -fPIC', LDFLAGS='-L' + str(prefix / 'lib'),
                      CPPFLAGS='-I' + str(prefix / 'include'))
    if ps5:
        run(ROOT / 'cross/setup.sh')
        assert "system = 'freebsd'" in (base / 'cross.ini').read_text()
        os.environ.update(AR=str(ROOT / '.sdk/bin/prospero-ar'), RANLIB=str(ROOT / '.sdk/bin/prospero-ranlib'))

    def source(name):
        pin = pins[name]
        archive = cache / pin['archive']
        if not archive.exists():
            urllib.request.urlretrieve(pin['url'], archive)
        if hashlib.sha256(archive.read_bytes()).hexdigest() != pin['sha256']:
            raise SystemExit('SHA256 mismatch: ' + str(archive))
        dest = base / 'sources' / pin['source_dir']
        if not dest.exists():
            dest.parent.mkdir(parents=True, exist_ok=True)
            with tarfile.open(archive) as tar:
                tar.extractall(dest.parent, filter='data')
        return dest

    def autotools(name, subdir='', options=()):
        src = source(name) / subdir
        out = base / ('pulse-deps-sanitize' if args.sanitize else 'pulse-deps') / name
        out.mkdir(parents=True, exist_ok=True)
        configure_args = ['--prefix=' + str(prefix), '--libdir=' + str(prefix / 'lib'),
                          '--disable-shared', '--enable-static',
                          *(['--host=x86_64-unknown-freebsd'] if ps5 else []), *options]
        stamp = out / '.ps5wl-configure'
        config = json.dumps([cc, configure_args])
        if not (out / 'Makefile').exists() or not stamp.exists() or stamp.read_text() != config:
            run(src / 'configure', *configure_args, cwd=out)
            stamp.write_text(config)
        run('make', '-j' + JOBS, cwd=out)
        run('make', 'install', cwd=out)

    autotools('libltdl', 'libltdl', options=['--enable-ltdl-install'])
    autotools('speexdsp', options=['--disable-examples', '--disable-sse'])
    src = source('libsndfile')
    out = base / ('pulse-deps-sanitize' if args.sanitize else 'pulse-deps') / 'libsndfile'
    run('cmake', '-S', src, '-B', out, '-G', 'Ninja', '-DCMAKE_INSTALL_PREFIX=' + str(prefix),
        '-DCMAKE_POLICY_VERSION_MINIMUM=3.5', '-DCMAKE_INSTALL_LIBDIR=lib',
        '-DBUILD_SHARED_LIBS=OFF', '-DBUILD_PROGRAMS=OFF',
        '-DBUILD_EXAMPLES=OFF', '-DBUILD_TESTING=OFF', '-DENABLE_EXTERNAL_LIBS=OFF',
        '-DENABLE_MPEG=OFF', '-DCMAKE_POSITION_INDEPENDENT_CODE=ON',
        *(['-DCMAKE_TOOLCHAIN_FILE=' + str(ROOT / 'cross/prospero.cmake'),
           '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_C_FLAGS_RELEASE=-O2 -DNDEBUG',
           '-DCMAKE_EXPORT_COMPILE_COMMANDS=ON'] if ps5 else []))
    run('cmake', '--build', out, '-j', JOBS)
    run('cmake', '--install', out)
    src = source('pulseaudio')
    patches = sorted((ROOT / 'deps/pulseaudio/common-patches').glob('*.patch'))
    if ps5:
        patches += sorted((ROOT / 'deps/pulseaudio/patches').glob('*.patch'))
    # Patch sets are immutable per extracted tree. A changed set regenerates
    # only this downloaded PA source, never hand-maintained repository files.
    digest = hashlib.sha256(b''.join(p.name.encode() + p.read_bytes() for p in patches)).hexdigest()
    stamp = src / '.ps5wl-patch-set'
    if not stamp.exists() or stamp.read_text() != digest:
        shutil.rmtree(src)
        src = source('pulseaudio')
        for patch in patches:
            run('patch', '-p1', '-i', patch, cwd=src)
        stamp.write_text(digest)
    shutil.copy2(ROOT / 'audio/module-ps5-sink.c', src / 'src/modules/module-ps5-sink.c')
    if ps5 and profile == '1':
        shutil.copy2(ROOT / 'deps/pulseaudio/ps5wl-sink-profile.h',
                     src / 'src/modules/ps5wl-sink-profile.h')
        run('patch', '-p1', '-i', ROOT / 'deps/pulseaudio/ps5wl-sink-profile.diff', cwd=src)
    embedded = src / 'src/embedded'
    embedded.mkdir(exist_ok=True)
    for filename in ['embedded.c', 'builtins.c', 'meson.build', 'tone-client.c']:
        shutil.copy2(ROOT / 'audio' / filename, embedded / filename)
    for filename in ['ps5log.c', 'ps5log.h']:
        shutil.copy2(ROOT / 'common/ps5log' / filename, embedded / filename)
    profile = 'pulseaudio-sanitize' if args.sanitize else 'pulseaudio'
    out = base / profile
    opts = ['-Ddaemon=true', '-Dclient=true', '-Ddatabase=simple', '-Ddoxygen=false', '-Dman=false',
            '-Dtests=false', '-Dspeex=enabled', '-Drunning-from-build-tree=false', '-Dipv6=false',
            '-Ddefault_library=static', '-Db_sanitize=' + ('address,undefined' if args.sanitize else 'none')]
    for feature in ['alsa', 'asyncns', 'avahi', 'bluez5', 'bluez5-gstreamer', 'consolekit', 'dbus',
                    'elogind', 'fftw', 'glib', 'gsettings', 'gstreamer', 'gtk', 'jack', 'lirc',
                    'openssl', 'orc', 'oss-output', 'samplerate', 'soxr', 'systemd', 'tcpwrap',
                    'udev', 'valgrind', 'x11', 'webrtc-aec']:
        opts += ['-D' + feature + '=disabled']
    data_root = os.environ.get('PS5WL_DATA_ROOT') or '/data/ps5wl'
    buildtype = ['--buildtype=debugoptimized']
    if ps5:
        buildtype = ['--buildtype=release', '-Doptimization=2', '-Db_ndebug=true']
        opts += ['--cross-file=' + str(base / 'cross.ini'), '--native-file=' + str(base / 'native.ini'),
                 '-Dc_args=-I' + str(prefix / 'include') + ' -D__PS5__ ' +
                 shlex.quote(f'-DPS5WL_DATA_ROOT="{data_root}"')]
    run('meson', 'setup', *(['--reconfigure'] if (out / 'build.ninja').exists() else []), out, src,
        '--prefix=' + str(prefix), '--libdir=lib', *buildtype, *opts)
    run('meson', 'compile', '-C', out, '-j', JOBS)
    if not ps5:
        run('meson', 'install', '-C', out, '--no-rebuild')
    # Compositor uses the build archives, not PA's public client-only .pc file.
    # Meson groups these archives when linking the compositor.
    archives = [
        out / 'src/embedded/libps5wl-pulse.a',
        *[out / ('src/modules/' + name + '.a') for name in
          ['module-ps5-sink', 'module-native-protocol-unix', 'module-native-protocol-tcp', 'module-suspend-on-idle']],
        out / 'src/pulsecore/libpulsecore-17.0.a',
        out / 'src/pulsecore/libprotocol-native.a',
        out / 'src/pulse/libpulse.a', out / 'src/libpulsecommon-17.0.a',
        *[prefix / ('lib/lib' + name + '.a') for name in ['sndfile', 'speexdsp', 'ltdl']]]
    pc = prefix / 'lib/pkgconfig/ps5wl-pulse.pc'
    pc.parent.mkdir(parents=True, exist_ok=True)
    pc.write_text('Name: ps5wl-pulse\nDescription: Embedded PulseAudio 17.0\nVersion: 17.0\n'
                  'ps5wl_data_root=' + data_root + '\n'
                  'Libs: ' + ' '.join(map(str, archives)) +
                  ' -pthread' + ('' if ps5 else ' -lm -ldl -lrt') + '\n')
    if ps5:
        shutil.copy2(out / 'src/embedded/ps5wl-pacat.elf', out / 'ps5wl-pacat.elf')
    print('Embedded PulseAudio dependency:', pc)


if __name__ == '__main__':
    main()
