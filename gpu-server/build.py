#!/usr/bin/env python3
"""Build the pinned Venus gpud and PS5 host virgl/Zink renderer in env/run."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tarfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'deps'))
from sources import CACHE, fetch

BASE = ROOT / 'build/gpud'

def source_hashes(src):
    """Hash both the tracked GPUD recipe and the patched private renderer."""
    sources = {}
    for tree in (ROOT/'gpu-server', src):
        if not tree.is_dir():
            raise RuntimeError(f'GPU source tree missing: {tree}')
        for path in sorted(tree.rglob('*')):
            if path.is_file() and (path.suffix in ('.c', '.h', '.py', '.json', '.yaml', '.patch', '.in', '.meson')
                                   or path.name.startswith('meson')):
                sources[str(path.relative_to(ROOT))] = hashlib.sha256(path.read_bytes()).hexdigest()
    for path in (ROOT/'deps/versions.lock.json', ROOT/'common/ps5log/ps5log.c',
                 ROOT/'common/ps5log/ps5log.h', ROOT/'common/ps5log/thread_profile.h',
                 ROOT/'build/ps5/cross.ini',
                 ROOT/'build/ps5/native.ini', ROOT/'cross/compiler.sh'):
        if not path.is_file():
            raise RuntimeError(f'GPU build input missing: {path}')
        sources[str(path.relative_to(ROOT))] = hashlib.sha256(path.read_bytes()).hexdigest()
    log = ROOT/'common/ps5log'
    for path in (log/'pf.c', log/'pf.h', *sorted(log.glob('pf_kinds_*.h'))):
        sources[str(path.relative_to(ROOT))] = hashlib.sha256(path.read_bytes()).hexdigest()
    return sources

def source_receipt(src, archive, built, settings):
    """Bind the installed archive to every local and patched renderer input."""
    sources = source_hashes(src)
    if not archive.is_file() or not built.is_file():
        raise RuntimeError(f'GPU archive or pinned source tar missing: {built} {archive}')
    return {
        'schema': 1,
        'settings': settings,
        'source_sha256': sources,
        'upstream_sha256': hashlib.sha256(archive.read_bytes()).hexdigest(),
        'archive_sha256': hashlib.sha256(built.read_bytes()).hexdigest(),
    }

def verify_receipt(path, src, archive, built, expected_settings):
    if not path.is_file():
        raise RuntimeError(f'GPU source receipt missing: {path}; rebuild gpu-server/build.py ps5')
    recorded = json.loads(path.read_text())
    settings = recorded.get('settings')
    if settings != expected_settings:
        raise RuntimeError(f'GPU archive profile mismatch: expected {expected_settings}, '
                           f'found {settings}; rebuild gpu-server/build.py ps5')
    current = source_receipt(src, archive, built, expected_settings)
    if recorded != current:
        source_diff = sorted(k for k in set(recorded['source_sha256']) | set(current['source_sha256'])
                             if recorded['source_sha256'].get(k) != current['source_sha256'].get(k))
        raise RuntimeError(f'GPU archive stale: source differences={source_diff[:12]}, '
                           f'archive expected={recorded["archive_sha256"]} '
                           f'actual={current["archive_sha256"]}; rebuild gpu-server/build.py ps5')
    print(f'GPU archive source receipt verified sha256={current["archive_sha256"]} '
          f'files={len(current["source_sha256"])} receipt={path}')

def run(*args, env=None, cwd=None):
    subprocess.run(list(map(str, args)), check=True, env=env, cwd=cwd)

def build_ps5_epoxy(prefix, pins, lib_dir, timeline):
    pin = pins['libepoxy']
    archive = fetch(pin)
    archive_data = archive.read_bytes()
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
        '--buildtype=release', '-Doptimization=2', '-Db_ndebug=true',
        '-Dc_args=' + shlex.quote(f'-DPS5WL_LIB_DIR="{lib_dir}"') +
        (' -DPS5WL_GPU_TIMELINE=1' if timeline else ''),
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
    p.add_argument('--virgl-gl', action='store_true',
                   help='build real EGL/VirGL on a native host for guest qualification')
    p.add_argument('--host3d', action='store_true', help='enable tested persistent HOST3D GL blobs (off by default)')
    p.add_argument('--vtest-trace', action='store_true', help='PS5 diagnostic: log the last Venus vtest command after five idle seconds (off by default)')
    p.add_argument('--log-fwd', action='store_true', help='diagnostic: forward the process stderr (Mesa/Zink/RADV logs) to the console collector, rate limited (off by default)')
    p.add_argument('--capture', action='store_true', help='diagnostic: stream gpud wire (every request incl. virgl command streams) to PC via TCP 7727, .p5g binary, 3 GiB limit (off by default)')
    p.add_argument('--draw-sections', action='store_true', help='PS5 diagnostic (needs --phase-hist): time each section of every vrend draw (phase-hist draw-sections line); a TSC read per section, off by default')
    p.add_argument('--phase-hist', action='store_true', help='PS5 diagnostic: per-request phase, vrend fence and poll-wake histograms every 15 s (off by default)')
    p.add_argument('--submit-pc-profile', action='store_true', help='PS5 diagnostic: bound sampled virgl submit worker PCs (off by default)')
    p.add_argument('--verify', action='store_true', help='refuse a stale installed PS5 GPUD archive')
    a = p.parse_args()
    profile = os.environ.get('PS5WL_PROFILE', '0')
    timeline = os.environ.get('PS5WL_GPU_TIMELINE', '0') == '1'
    pf_capture = os.environ.get('PS5WL_PF', '0')
    if pf_capture not in ('0', '1'):
        p.error('PS5WL_PF must be 0 or 1')
    profiling = os.environ.get('PS5WL_PROFILING', '1')
    if profiling not in ('0', '1'):
        p.error('PS5WL_PROFILING must be 0 or 1')
    if profiling == '0' and (a.phase_hist or a.submit_pc_profile or pf_capture == '1'):
        p.error('PS5WL_PROFILING=0 leaves no room for --phase-hist, --submit-pc-profile or PS5WL_PF=1')
    if pf_capture == '1' and a.target != 'ps5':
        p.error('PS5WL_PF=1 requires the ps5 target')
    if timeline and a.target != 'ps5':
        p.error('PS5WL_GPU_TIMELINE=1 requires the ps5 target')
    a.phase_hist |= timeline
    data_root = os.environ.get('PS5WL_DATA_ROOT') or '/data/ps5wl'
    lib_dir = data_root if data_root == '/data/ps5wl' else data_root + '/lib'
    if profile not in ('0', '1'):
        p.error('PS5WL_PROFILE must be 0 or 1')
    if a.host3d and a.target != 'ps5':
        p.error('--host3d requires the ps5 target')
    if a.vtest_trace and a.target != 'ps5':
        p.error('--vtest-trace requires the ps5 target')
    if a.capture and a.target != 'ps5':
        p.error('--capture requires the ps5 target')
    if a.phase_hist and a.target != 'ps5':
        p.error('--phase-hist requires the ps5 target')
    if a.draw_sections and not a.phase_hist:
        p.error('--draw-sections requires --phase-hist')
    if a.submit_pc_profile and a.target != 'ps5':
        p.error('--submit-pc-profile requires the ps5 target')
    if profile == '1' and a.target != 'ps5':
        p.error('PS5WL_PROFILE=1 requires the ps5 target')
    if os.environ.get('PS5WL_BUILD_ENV') != '1':
        p.error('run through env/run')
    pins = {x['name']: x for x in json.loads((ROOT/'deps/versions.lock.json').read_text())['dependencies']}
    pin = pins['virglrenderer']
    archive = CACHE / pin['archive']
    src = BASE/'sources'/pin['source_dir']
    build = BASE/(a.target + ('-sanitize' if a.sanitize else ''))
    prefix = ROOT/'build/ps5/sysroot' if a.target == 'ps5' else build/'install'
    installed = prefix/'lib/libps5wl-gpud.a'
    receipt = prefix/'lib/libps5wl-gpud.a.source-receipt.json'
    settings = {'target': 'ps5', 'profile': profile, 'host3d': a.host3d,
                'optimization': 2, 'debug': False, 'ndebug': True,
                'vtest_trace': a.vtest_trace, 'submit_pc_profile': a.submit_pc_profile,
                'phase_hist': a.phase_hist, 'data_root': data_root,
                **({'timeline': True} if timeline else {}),
                **({'pf_capture': True} if pf_capture == '1' else {}),
                **({'profiling': False} if profiling == '0' else {}),
                **({'draw_sections': True} if a.draw_sections else {}),
                **({'log_fwd': True} if a.log_fwd else {}),
                **({'capture': True} if a.capture else {})}
    if a.verify:
        if a.target != 'ps5' or a.sanitize:
            p.error('--verify requires an installed non-sanitized PS5 GPUD')
        verify_receipt(receipt, src, archive, installed, settings)
        return
    fetch(pin)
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
    options = ['-Dvkr_source='+str(src), '--prefix='+str(prefix), '-Ddata_root='+data_root]
    options += ['-Dps5_profile=' + ('true' if profile == '1' else 'false')]
    options += ['-Dpf_capture=' + ('true' if pf_capture == '1' else 'false')]
    options += ['-Dc_args=-DPS5WL_GPUD_HOST3D=' + ('1' if a.host3d else '0') +
                ' -DPS5WL_GPUD_VTEST_TRACE=' + ('1' if a.vtest_trace else '0') +
                ' -DPS5WL_GPUD_SUBMIT_PC_PROFILE=' + ('1' if a.submit_pc_profile else '0') +
                ' -DPS5WL_GPUD_PHASE_HIST=' + ('1' if a.phase_hist else '0') +
                (' -DPS5WL_PROFILING=0 -DPS5WL_GPUD_SLOW_REQUEST=0' if profiling == '0' else '') +
                ' -DPS5WL_GPUD_DRAW_SECTIONS=' + ('1' if a.draw_sections else '0') +
                ' -DPS5WL_GPUD_LOG_FWD=' + ('1' if a.log_fwd else '0') +
                ' -DPS5WL_GPUD_CAPTURE_DEFAULT=' + ('1' if a.capture else '0')]
    if a.sanitize:
        options += ['-Db_sanitize=address,undefined','-Db_lundef=false']
    else:
        options += ['--buildtype=release', '-Doptimization=2', '-Db_ndebug=true']
    if a.virgl_gl and a.target == 'host':
        options += ['-Dvirgl_gl=true']
    if a.target == 'ps5':
        run(ROOT/'cross/bootstrap-compat.sh')
        for name in ('egl', 'gl'):
            if not (prefix/'lib/pkgconfig'/f'{name}.pc').is_file():
                raise RuntimeError(f'PS5 Mesa {name}.pc missing: build deps/mesa/build.py ps5 first')
        build_ps5_epoxy(prefix, pins, lib_dir, timeline)
        options += ['--cross-file='+str(ROOT/'build/ps5/cross.ini')]
        options += ['-Dvirgl_gl=true']
        options += ['-Dgpu_timeline=' + ('true' if timeline else 'false')]
    inputs_before = source_hashes(src) if a.target == 'ps5' and not a.sanitize else None
    option_schema = hashlib.sha256((ROOT/'gpu-server/meson_options.txt').read_bytes()).hexdigest()
    option_stamp = build/'.ps5wl-option-schema'
    setup_mode = []
    if (build/'build.ninja').exists():
        # Load the new option schema before passing options the old build
        # doesn't know about; leave the existing generated artifacts intact.
        if not option_stamp.exists() or option_stamp.read_text() != option_schema:
            run('meson', 'setup', '--reconfigure', '--clearcache', build, ROOT/'gpu-server')
        setup_mode = ['--reconfigure']
    run('meson','setup',build,ROOT/'gpu-server',*setup_mode,*options)
    option_stamp.write_text(option_schema)
    run('meson','compile','-C',build,'-j',os.environ.get('JOBS','8'))
    run('meson','install','-C',build,'--no-rebuild')
    if inputs_before is not None and source_hashes(src) != inputs_before:
        raise RuntimeError('GPU sources changed during compile/install; archive source receipt refused')
    if a.target == 'ps5' and not a.sanitize:
        provenance = source_receipt(src, archive, installed, settings)
        receipt.write_text(json.dumps(provenance, indent=2, sort_keys=True) + '\n')
        print(f'GPUD archive built sha256={provenance["archive_sha256"]} '
              f'source_sha256_count={len(provenance["source_sha256"])} receipt={receipt}')

if __name__ == '__main__':
    main()
