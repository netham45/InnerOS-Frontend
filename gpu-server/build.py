#!/usr/bin/env python3
"""Build the pinned Venus gpud and PS5 host virgl/Zink renderer in env/run."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
BASE = ROOT / 'build/gpud'

def run(*args, env=None, cwd=None):
    subprocess.run(list(map(str, args)), check=True, env=env, cwd=cwd)

def build_ps5_epoxy(prefix, pins):
    pin = pins['libepoxy']
    archive = ROOT/'.cache/deps'/pin['archive']
    if not archive.exists():
        archive.parent.mkdir(parents=True, exist_ok=True)
        with urllib.request.urlopen(pin['url'], timeout=120) as response, archive.open('wb') as output:
            shutil.copyfileobj(response, output)
    archive_data = archive.read_bytes()
    archive_digest = hashlib.sha256(archive_data).hexdigest()
    if archive_digest != pin['sha256']:
        raise RuntimeError(f'libepoxy archive SHA256 {archive_digest}, expected {pin["sha256"]}')
    patches = sorted((ROOT/'gpu-server/core/epoxy-patches').glob('*.patch'))
    digest = hashlib.sha256(archive_data + b''.join(p.read_bytes() for p in patches)).hexdigest()
    source = BASE/'sources'/pin['source_dir']
    stamp = source/'.ps5wl-patches'
    if source.exists() and (not stamp.exists() or stamp.read_text() != digest):
        shutil.rmtree(source)
    if not source.exists():
        source.parent.mkdir(parents=True, exist_ok=True)
        with tarfile.open(archive) as tar:
            tar.extractall(source.parent, filter='data')
        for patch in patches:
            run('patch', '--batch', '-p1', '-i', patch, cwd=source)
        stamp.write_text(digest)
    build = BASE/'ps5-epoxy'
    env = os.environ.copy()
    env.update(PKG_CONFIG_PATH='', PKG_CONFIG_DIR='',
               PKG_CONFIG_LIBDIR=os.pathsep.join(str(prefix/d) for d in
                                                  ('lib/pkgconfig', 'share/pkgconfig')))
    env.pop('PKG_CONFIG_SYSROOT_DIR', None)
    mode = ['--reconfigure'] if (build/'build.ninja').exists() else []
    run('meson', 'setup', build, source, *mode,
        '--prefix='+str(prefix), '--libdir=lib',
        '--cross-file='+str(ROOT/'build/ps5/cross.ini'),
        '--native-file='+str(ROOT/'build/ps5/native.ini'),
        '--default-library=static', '-Dglx=no', '-Degl=yes',
        '-Dx11=false', '-Dtests=false', '-Ddocs=false', env=env)
    run('meson', 'compile', '-C', build, '-j', os.environ.get('JOBS', '8'), env=env)
    run('meson', 'install', '-C', build, '--no-rebuild', env=env)
    # The PS5 cross pkg-config searches lib/pkgconfig, while libepoxy's Meson
    # defaults its architecture-independent metadata to libdata/pkgconfig.
    (prefix/'libdata/pkgconfig/epoxy.pc').replace(prefix/'lib/pkgconfig/epoxy.pc')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('target', choices=['host', 'ps5'])
    p.add_argument('--sanitize', action='store_true')
    a = p.parse_args()
    profile = os.environ.get('PS5WL_PROFILE', '0')
    if profile not in ('0', '1'):
        p.error('PS5WL_PROFILE must be 0 or 1')
    if profile == '1' and a.target != 'ps5':
        p.error('PS5WL_PROFILE=1 requires the ps5 target')
    if os.environ.get('PS5WL_BUILD_ENV') != '1':
        p.error('run through env/run')
    pins = {x['name']: x for x in json.loads((ROOT/'deps/versions.lock.json').read_text())['dependencies']}
    pin = pins['virglrenderer']
    archive = ROOT/'.cache/deps'/pin['archive']
    if not archive.exists():
        archive.parent.mkdir(parents=True, exist_ok=True)
        with urllib.request.urlopen(pin['url'], timeout=120) as response, archive.open('wb') as output:
            shutil.copyfileobj(response, output)
    if hashlib.sha256(archive.read_bytes()).hexdigest() != pin['sha256']:
        raise RuntimeError('virglrenderer archive checksum mismatch')
    src = BASE/'sources'/pin['source_dir']
    patches = sorted((ROOT/'gpu-server/core/patches').glob('*.patch'))
    digest = hashlib.sha256(b''.join(x.read_bytes() for x in patches)).hexdigest()
    stamp = src/'.ps5wl-patches'
    if src.exists() and (not stamp.exists() or stamp.read_text() != digest):
        shutil.rmtree(src)
    if not src.exists():
        src.parent.mkdir(parents=True, exist_ok=True)
        with tarfile.open(archive) as t:
            t.extractall(src.parent, filter='data')
        for patch in patches:
            subprocess.run(['patch', '--batch', '-p1', '-i', str(patch)], cwd=src, check=True)
        stamp.write_text(digest)
    build = BASE/(a.target + ('-sanitize' if a.sanitize else ''))
    prefix = ROOT/'build/ps5/sysroot' if a.target == 'ps5' else build/'install'
    options = ['-Dvkr_source='+str(src), '--prefix='+str(prefix)]
    options += ['-Dps5_profile=' + ('true' if profile == '1' else 'false')]
    if a.sanitize:
        options += ['-Db_sanitize=address,undefined','-Db_lundef=false']
    if a.target == 'ps5':
        run(ROOT/'cross/bootstrap-compat.sh')
        for name in ('egl', 'gl'):
            if not (prefix/'lib/pkgconfig'/f'{name}.pc').is_file():
                raise RuntimeError(f'PS5 Mesa {name}.pc missing: build deps/mesa/build.py ps5 first')
        build_ps5_epoxy(prefix, pins)
        options += ['--cross-file='+str(ROOT/'build/ps5/cross.ini')]
        options += ['-Dvirgl_gl=true']
    option_schema = hashlib.sha256((ROOT/'gpu-server/meson_options.txt').read_bytes()).hexdigest()
    option_stamp = build/'.ps5wl-option-schema'
    if (build/'build.ninja').exists():
        setup_mode = ['--reconfigure', '--clearcache'] if option_stamp.exists() and option_stamp.read_text() == option_schema else ['--wipe']
    else:
        setup_mode = []
    run('meson','setup',build,ROOT/'gpu-server',*setup_mode,*options)
    option_stamp.write_text(option_schema)
    run('meson','compile','-C',build,'-j',os.environ.get('JOBS','8'))
    run('meson','install','-C',build,'--no-rebuild')

if __name__ == '__main__':
    main()
