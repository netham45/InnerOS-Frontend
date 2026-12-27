#!/usr/bin/env python3
"""Build pinned pacbrew RADV, Venus payloads and host Vulkan stand-ins."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tarfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'deps'))
from sources import fetch as fetch_archive
from cache_id import cache_id, gl_cache_id

BASE = ROOT / 'build/mesa'
PINS = {p['name']: p for p in json.loads((ROOT / 'deps/versions.lock.json').read_text())['dependencies']}
JOBS = os.environ.get('JOBS', str(min(os.cpu_count() or 1, 12)))


def run(args, env=None, cwd=None):
    print('+', ' '.join(map(str, args)), flush=True)
    subprocess.run(list(map(str, args)), check=True, env=env, cwd=cwd)


def fetch(name):
    return fetch_archive(PINS[name])


def source(name):
    pin = PINS[name]
    archive = fetch(name)
    destination = BASE / 'sources' / pin['source_dir']
    if not destination.exists():
        destination.parent.mkdir(parents=True, exist_ok=True)
        with tarfile.open(archive) as tar:
            tar.extractall(destination.parent, filter='data')
    return destination


def prepare(driver='radv'):
    recipe = source('pacbrew-mesa') / 'mesa'
    patches = sorted(recipe.glob('*.patch')) + sorted((ROOT / 'deps/mesa/patches').glob('*.patch'))
    syncfd_files = ([ROOT / 'deps/mesa/ps5_syncfd.c',
                     ROOT / 'deps/mesa/ps5_syncfd.h',
                     ROOT / 'gpu-server/core/ps5_sampler_signal.h'] if driver == 'radv' else [])
    if driver == 'venus':
        patches += sorted((ROOT / 'deps/mesa/venus-patches').glob('*.patch'))
    digest = hashlib.sha256(fetch('mesa').read_bytes() +
                            b''.join(p.read_bytes() for p in patches + syncfd_files)).hexdigest()
    suffix = '-venus' if driver == 'venus' else ''
    destination = BASE / 'sources' / (PINS['mesa']['source_dir'] + suffix)
    stamp = destination / '.ps5wl-mesa-source'
    if not stamp.exists() or stamp.read_text() != digest:
        if destination.exists():
            shutil.rmtree(destination)
        destination.parent.mkdir(parents=True, exist_ok=True)
        if suffix:
            with tarfile.open(fetch('mesa')) as tar:
                members = tar.getmembers()
                for member in members:
                    member.name = member.name.replace(PINS['mesa']['source_dir'], destination.name, 1)
                    if member.issym() or member.islnk():
                        member.linkname = member.linkname.replace(PINS['mesa']['source_dir'], destination.name, 1)
                tar.extractall(destination.parent, members=members, filter='data')
        else:
            destination = source('mesa')
        for patch in patches:
            run(['patch', '--batch', '-p1', '-i', patch], cwd=destination)
        for file in syncfd_files:
            shutil.copyfile(file, destination / 'src/amd/vulkan/winsys/ps5' / file.name)
        stamp.write_text(digest)
    return destination, digest


# The options that reach the compiler: the C and C++ flags, which drivers and which compiler back end, the RADV options. Link options, prefixes and the
# platform list do not change a shader binary.
ID_OPTION_PREFIXES = ('-Dc_args=', '-Dcpp_args=', '-Dllvm=', '-Dvulkan-drivers=', '-Dradv-', '-Dshader-cache=', '-Dzlib=')


GL_ID_OPTION_PREFIXES = ('-Dc_args=', '-Dcpp_args=', '-Dllvm=', '-Dgallium-drivers=', '-Dopengl=', '-Dgles1=', '-Dgles2=', '-Dshader-cache=')


def id_flags(target, options, env, prefixes):
    flags = ['target=' + target, 'buildtype=release']
    for option in options:
        text = str(option)
        if text.startswith(prefixes) and not text.startswith('-Dradv-build-id='):
            flags.append(text.replace(str(ROOT), '<root>'))
    if target == 'ps5':
        flags += ['-Doptimization=2', '-Db_ndebug=true']
        for name in ('cross/compiler.sh', 'cross/public-loader.dyn'):
            flags.append(name + '=' + hashlib.sha256((ROOT / name).read_bytes()).hexdigest())
        compiler = Path(env.get('PS5_PAYLOAD_SDK', ROOT / '.sdk')) / 'bin/prospero-clang'
    else:
        compiler = Path(env.get('CC', 'cc'))
    try:
        version = subprocess.check_output([str(compiler), '--version'], text=True, env=env).splitlines()[0]
    except (OSError, subprocess.CalledProcessError, IndexError):
        version = 'unknown'
    flags.append('compiler=' + version.replace(str(ROOT), '<root>'))
    return flags


def cache_id_options(src, target, options, env):
    """The shader cache ids of RADV and Zink (-Dradv-build-id, -Dzink-build-id): hashes of the compiler's sources and of the build flags, so that they change when the compiled
    output can change and not when a patch only touches the queue, the memory or the winsys (deps/mesa/cache_id.py says what is hashed and why)."""
    radv = cache_id(src, id_flags(target, options, env, ID_OPTION_PREFIXES))
    print('radv shader cache id', radv, flush=True)
    if target != 'ps5':
        return ['-Dradv-build-id=' + radv]
    zink = gl_cache_id(src, id_flags(target, options, env, GL_ID_OPTION_PREFIXES))
    print('zink shader cache id', zink, flush=True)
    return ['-Dradv-build-id=' + radv, '-Dzink-build-id=' + zink]


def install_ps5_headers(src, prefix):
    # wlroots' Vulkan renderer needs headers before Mesa/RADV can be built.
    # The pinned Mesa archive and patch inputs were SHA-verified by prepare().
    for directory in ('vulkan', 'vk_video'):
        shutil.copytree(src / 'include' / directory,
                        prefix / 'include' / directory, dirs_exist_ok=True)
    pkgconfig = prefix / 'lib/pkgconfig'
    pkgconfig.mkdir(parents=True, exist_ok=True)
    (pkgconfig / 'vulkan-headers.pc').write_text(
        f'prefix={prefix}\nincludedir=${{prefix}}/include\n\n'
        'Name: vulkan-headers\nDescription: Pinned Mesa Vulkan headers (no loader)\n'
        f'Version: {PINS["mesa"]["version"]}\nCflags: -I${{includedir}}\n')


def configure(name, src, options, env):
    binary = BASE / name
    cross_signature = None
    stamp = binary / '.ps5wl-toolchain'
    if name == 'ps5' or name.startswith('ps5-'):
        run([ROOT / 'cross/bootstrap-compat.sh'], env=env)
        inputs = [ROOT / 'build/ps5/cross.ini', ROOT / 'build/ps5/native.ini',
                  ROOT / 'cross/compiler.sh', ROOT / 'cross/public-loader.dyn',
                  ROOT / 'build/ps5/runtime/libps5wl-fd-compat.a']
        cross_signature = hashlib.sha256(b''.join(p.read_bytes() for p in inputs)).hexdigest()
    args = ['meson', 'setup', binary, src, '--libdir=lib', '--buildtype=release',
            '--wrap-mode=nofallback', '-Dauto_features=disabled']
    if cross_signature is not None:
        args += ['-Doptimization=2', '-Db_ndebug=true']
    if (binary / 'meson-private/coredata.dat').exists():
        # Compiler-proxy arguments and injected archives are invisible to Ninja.
        # Match the compositor's clean compiler migration on signature changes.
        if cross_signature is not None and (
                not stamp.exists() or stamp.read_text() != cross_signature):
            args.append('--wipe')
        else:
            args.append('--reconfigure')
    run(args + options, env=env)
    if cross_signature is not None:
        stamp.write_text(cross_signature)
    return binary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('target', choices=['tools', 'host', 'host-model', 'ps5', 'prepare', 'headers-ps5'])
    parser.add_argument('--driver', choices=['radv', 'venus', 'lavapipe'], default='radv')
    parser.add_argument('--profile-dso-alloc', action='store_true',
                        help='PS5 RADV/Zink only: isolated Mesa DSO allocation-site (census) build, beside a -Dalloc_census=true compositor')
    args = parser.parse_args()
    pf_capture = os.environ.get('PS5WL_PF', '0')
    if pf_capture not in ('0', '1'):
        parser.error('PS5WL_PF must be 0 or 1')
    if args.profile_dso_alloc and (args.target != 'ps5' or args.driver != 'radv'):
        parser.error('--profile-dso-alloc requires ps5 --driver=radv')
    if os.environ.get('PS5WL_BUILD_ENV') != '1':
        raise SystemExit('Run through env/run deps/mesa/build.sh TARGET')
    if args.driver == 'lavapipe':
        run(['python3', ROOT / 'deps/mesa/lavapipe.py', args.target])
        return
    src, digest = prepare(args.driver)
    if args.target == 'ps5' and args.driver == 'radv':
        # Zink's scanout-bind images (patch 0014) resolve the scanout hint and RADV's memory query at runtime.
        options_scanout = '-DPS5WL_PS5_SCANOUT=1'
        if os.environ.get('PS5WL_GPU_TIMELINE') == '1':
            options_scanout += ' -DPS5WL_GPU_TIMELINE=1'
        pf_flags = ' -DPS5WL_PF=1 -I' + shlex.quote(str(ROOT / 'common/ps5log'))
    else:
        options_scanout = None
    if args.target == 'prepare':
        return
    if args.target == 'headers-ps5':
        install_ps5_headers(src, ROOT / 'build/ps5/sysroot')
        return
    env = os.environ.copy()
    # A caller's inherited environment must not opt production into wrapping.
    env.pop('PS5WL_MESA_ALLOC_DSO_WRAP', None)
    env.pop('PS5WL_MESA_ALLOC_DSO_WRAP_NAMES', None)
    env.setdefault('CC', str(ROOT / 'cross/bin/native-clang'))
    env.setdefault('CXX', str(ROOT / 'cross/bin/native-clang++'))
    common = ['-Dgallium-drivers=', '-Dplatforms=', '-Dglx=disabled', '-Degl=disabled',
              '-Dgbm=disabled', '-Dopengl=false', '-Dgles1=disabled', '-Dgles2=disabled',
              '-Dvalgrind=disabled', '-Dlibunwind=disabled', '-Dzstd=disabled',
              '-Dexpat=disabled', '-Dxmlconfig=disabled', '-Dbuild-tests=false',
              '-Dvulkan-layers=', '-Dvideo-codecs=']
    if args.target == 'tools':
        binary = configure('tools', src, common + ['-Dvulkan-drivers=', '-Dmesa-clc=enabled',
                            '-Dinstall-mesa-clc=true', '-Dllvm=enabled', '-Dshared-llvm=enabled',
                            '-Dspirv-tools=enabled', '-Dc_link_args=-fuse-ld=lld',
                            '-Dcpp_link_args=-fuse-ld=lld'], env)
        run(['meson', 'compile', '-C', binary, '-j', JOBS,
             'src/compiler/clc/mesa_clc', 'src/compiler/spirv/vtn_bindgen2'], env=env)
        return
    target = 'host' if args.target == 'host-model' else args.target
    dependencies = ROOT / 'build' / target / 'sysroot'
    prefix = (BASE / 'ps5-alloc-site/sysroot' if args.profile_dso_alloc else
              BASE / 'host-model/sysroot' if args.target == 'host-model' else
              ROOT / 'build' / target / 'venus' if args.driver == 'venus' else dependencies)
    env.update(PKG_CONFIG_PATH='', PKG_CONFIG_DIR='', PKG_CONFIG_LIBDIR=os.pathsep.join(
        [str(dependencies / 'lib/pkgconfig'), str(dependencies / 'share/pkgconfig')]))
    env.pop('PKG_CONFIG_SYSROOT_DIR', None)
    env['PATH'] = os.pathsep.join([str(BASE / 'tools/src/compiler/clc'),
                                 str(BASE / 'tools/src/compiler/spirv'),
                                 str(ROOT / 'build/host/sysroot/bin'), env['PATH']])
    options = [x for x in common if x != '-Dplatforms='] + ['-Dplatforms=wayland',
               '--prefix=' + str(prefix), '--default-library=shared', '-Dmesa-clc=system',
               '-Dshader-cache=disabled', '-Dzlib=disabled']
    if target == 'ps5' and args.driver == 'radv':
        # Both Zink's VkPipelineCache and RADV's internal pipeline/shader
        # caches require Mesa's on-disk cache and a real compressor. The PS5
        # dependency build provides zlib in the native sysroot; never fall
        # back to an uncompressed or unpinned build.
        options[-2:] = ['-Dshader-cache=enabled', '-Dzlib=enabled']
        if os.environ.get('PS5WL_GPU_TIMELINE') == '1':
            options += ['-Dradv-u_trace=true']
        else:
            options += ['-Dradv-u_trace=false']
    census_dso = bool(args.profile_dso_alloc)
    wrap_dso = False
    id_options = None
    if args.target == 'host-model':
        if args.driver != 'radv':
            parser.error('host-model requires --driver=radv')
        options += ['-Dvulkan-drivers=amd', '-Dradv-winsys=ps5', '-Dllvm=disabled']
    elif target == 'ps5':
        options += ['--cross-file', ROOT / 'build/ps5/cross.ini', '--native-file',
                    ROOT / 'build/ps5/native.ini', '-Dllvm=disabled',
                    '-Dcpp_args=-I' + str(dependencies / 'include')]
        # SDK rtld ignores RUNPATH for nested DT_NEEDED (probes/audio P8);
        # the foreground launcher must also supply LD_LIBRARY_PATH.
        data_root = os.environ.get('PS5WL_DATA_ROOT') or '/data/ps5wl'
        lib_dir = data_root if data_root == '/data/ps5wl' else data_root + '/lib'
        options += ['-Dc_link_args=-Wl,-rpath,' + lib_dir,
                    '-Dcpp_link_args=-Wl,-rpath,' + lib_dir]
        if args.driver == 'venus':
            options += ['-Dvulkan-drivers=virtio', '-Dvenus-ps5=true']
        else:
            # The console needs the host virgl OpenGL renderer through Mesa
            # Zink on this same RADV, not a software rasterizer. Mesa's
            # surfaceless EGL platform is added automatically when EGL is
            # enabled; it is not a selectable -Dplatforms value.
            replaced = ('-Dgallium-drivers=', '-Dplatforms=', '-Degl=',
                        '-Dopengl=', '-Dgles1=', '-Dgles2=')
            options = [x for x in options
                       if not isinstance(x, str) or not x.startswith(replaced)]
            options += ['-Dgallium-drivers=zink', '-Dplatforms=',
                        '-Degl-native-platform=surfaceless', '-Degl=enabled',
                        '-Dopengl=true', '-Dgles1=enabled', '-Dgles2=enabled',
                        '-Dvulkan-drivers=amd', '-Dradv-winsys=ps5']
            options = [x for x in options if not isinstance(x, str) or
                       not x.startswith(('-Dc_args=', '-Dcpp_args='))]
            # heap accounting (common/census + the pf HEAP_* records): the production PS5 RADV/Zink build carries the DSO allocation wrappers too, so the heap of
            # libvulkan/libgallium/libEGL is booked to the thread and Venus context that allocated it.  The wrapper reports to the payload's exports (weak: a payload
            # without them just does not report).  PS5WL_HEAP_ACCOUNTING=0 (the release build profile) leaves out the reports and keeps the process heap;
            # --profile-dso-alloc is the separate prefix for the census compositor.
            wrap_dso = True
            census_dso = census_dso or os.environ.get('PS5WL_HEAP_ACCOUNTING', '1') == '1'
            # census build: the DSO wrapper walks the frame-pointer chain of the allocating Mesa function
            frame_flags = ' -fno-omit-frame-pointer -fno-optimize-sibling-calls'

            def flags(pf, frame):
                extra = options_scanout + (pf_flags if pf else '') + (frame_flags if frame else '')
                return ['-Dc_args=' + extra, '-Dcpp_args=-I' + str(dependencies / 'include') + ' ' + extra]
            # No profiling flag can change a shader binary, so the shader cache ids are always those of the profiled build: a user who changes from one
            # build profile to the other keeps the shader caches.
            id_options = options + flags(True, True)
            options += flags(pf_capture == '1', census_dso)
    else:
        drivers = 'virtio,swrast' if args.driver == 'venus' else 'swrast'
        options += ['-Dvulkan-drivers=' + drivers, '-Dllvm=enabled', '-Dshared-llvm=enabled']
    if args.driver == 'radv' and args.target in ('host-model', 'ps5'):
        # The cache id covers what can change a shader binary, not every patch byte (deps/mesa/cache_id.py).
        options += cache_id_options(src, args.target, id_options or options, env)
    name = ('ps5-alloc-site' if args.profile_dso_alloc else
            'host-model' if args.target == 'host-model' else
            target + '-venus' if args.driver == 'venus' else target)
    binary = configure(name, src, options, env)
    if wrap_dso:
        # Only the shared Mesa links get the wrapper object (cross/compiler.sh).  Its references to the compositor's exports (census events, the
        # big-heap allocator ps5wl_malloc & co.) are weak: a payload without them loads, does not report, and keeps every DSO allocation on the SDK
        # allocator; so the links keep --no-undefined.
        wrapper = binary / 'ps5_alloc_dso_wrap.o'
        sdk = Path(env.get('PS5_PAYLOAD_SDK', ROOT / '.sdk'))
        # -fexceptions: a full payload heap throws std::bad_alloc out of the wrapped operator new, through the wrapper's frame.
        run([sdk / 'bin/prospero-clang', '-c', '-O2', '-fPIC', '-fexceptions', '-fno-omit-frame-pointer', '-fno-optimize-sibling-calls',
             '-DPS5WL_DSO_CENSUS=' + str(int(census_dso)), '-DPS5WL_DSO_ROUTE=1', ROOT / 'deps/mesa/ps5_alloc_dso_wrap.c', '-o', wrapper], env=env)
        env['PS5WL_MESA_ALLOC_DSO_WRAP'] = str(wrapper)
        # The C++ operator new / delete forms the SDK exports (libSceLibcInternal) are wrapped too: ps5_alloc_dso_wrap.c sends a `new` to the payload's heaps (std::bad_alloc when they are full) and
        # every delete form first asks whether the block is the payload's.  All delete forms must be here: a slab block must never reach an unwrapped one.
        cxx_new = ['_Znwm', '_Znam', '_ZnwmRKSt9nothrow_t', '_ZnamRKSt9nothrow_t', '_ZnwmSt11align_val_t', '_ZnamSt11align_val_t',
                   '_ZnwmSt11align_val_tRKSt9nothrow_t', '_ZnamSt11align_val_tRKSt9nothrow_t']
        cxx_delete = ['_ZdlPv', '_ZdaPv', '_ZdlPvm', '_ZdaPvm', '_ZdlPvRKSt9nothrow_t', '_ZdaPvRKSt9nothrow_t', '_ZdlPvSt11align_val_t', '_ZdaPvSt11align_val_t',
                      '_ZdlPvSt11align_val_tRKSt9nothrow_t', '_ZdaPvSt11align_val_tRKSt9nothrow_t', '_ZdlPvmRKSt9nothrow_t', '_ZdaPvmRKSt9nothrow_t',
                      '_ZdlPvmSt11align_val_t', '_ZdaPvmSt11align_val_t']
        env['PS5WL_MESA_ALLOC_DSO_WRAP_NAMES'] = ','.join(
            ['malloc', 'calloc', 'realloc', 'free', 'posix_memalign', 'aligned_alloc', 'memalign', 'malloc_usable_size'] +
            (['mmap', 'munmap'] if census_dso else []) + cxx_new + cxx_delete)
    run(['meson', 'compile', '-C', binary, '-j', JOBS], env=env)
    run(['meson', 'install', '-C', binary, '--no-rebuild'], env=env)
    if target == 'ps5':
        install_ps5_headers(src, prefix)
        # Exported GL interop API is needed by the in-process virgl producer.
        if args.driver == 'radv':
            shutil.copyfile(src / 'include/GL/mesa_glinterop.h',
                            prefix / 'include/GL/mesa_glinterop.h')
        # The console SDK's default libdir is libdata, while every other
        # cross dependency looks in lib/pkgconfig. Relocate all installed
        # Mesa metadata, not just Vulkan: gpud needs real EGL and GL here.
        metadata_dir = prefix / 'libdata/pkgconfig'
        pkgconfig = prefix / 'lib/pkgconfig'
        pkgconfig.mkdir(parents=True, exist_ok=True)
        for metadata in metadata_dir.glob('*.pc'):
            metadata.replace(pkgconfig / metadata.name)
        if args.driver == 'radv':
            # Catch symbol-map drift of the functions the frontend resolves by name.
            vulkan = prefix / 'lib/libvulkan.so.1'
            symbols = subprocess.check_output(['readelf', '--dyn-syms', '-W', str(vulkan)], text=True)
            exports = {
                fields[7].split('@', 1)[0]
                for fields in (line.split() for line in symbols.splitlines())
                if len(fields) >= 8 and fields[3:6] == ['FUNC', 'GLOBAL', 'DEFAULT'] and fields[6] != 'UND'
            }
            if pf_capture == '1':
                missing = {'ps5wl_radv_pf_set_sink', 'ps5wl_radv_pf_set_comp_sink',
                           'ps5wl_radv_pf_drain'} - exports
                if missing:
                    raise RuntimeError(f'{vulkan}: missing PF functions: {sorted(missing)}')

            # The console-proven lavapipe ICD also defines SDK public
            # dl*/mmap wrappers with weak private hooks. They work because
            # public calls have interposable GOT/PLT bindings: the native
            # payload's initialized wrappers take precedence at runtime.
            gallium_files = list((prefix / 'lib').glob('libgallium-*.so'))
            if len(gallium_files) != 1:
                raise RuntimeError(f'expected one Gallium DSO, found {gallium_files}')
            # The profile functions are in different DSOs. Explicitly check
            # their dynamic exports: visibility("default") alone is
            # insufficient when each Mesa linker script ends in local: *.
            for library, getter in ((vulkan, 'radv_ps5_cache_profile'),
                                    (gallium_files[0], 'zink_ps5_cache_profile')):
                exported = subprocess.check_output(
                    ['nm', '-D', '--defined-only', str(library)], text=True)
                if not any(line.split()[-1].split('@', 1)[0] == getter
                           for line in exported.splitlines() if line.split()):
                    raise RuntimeError(f'{library}: missing dynamic cache getter {getter}')
                print(f'PS5 cache getter export confirmed: {library}: {getter}')
            public = {'dlopen', 'dlsym', 'dladdr', 'dlclose', 'dlerror', 'mmap', 'mprotect'}
            private = {'__dlopen', '__dlsym', '__dladdr', '__dlclose',
                       '__dlerror', 'kernel_mprotect'}
            for library, required in (
                    (gallium_files[0], ('dlsym', 'dlclose', 'mmap')),
                    (prefix / 'lib/libGL.so.1.2.0', ('dlopen', 'dlsym'))):
                symbols = subprocess.check_output(
                    ['readelf', '--dyn-syms', '-W', str(library)], text=True)
                relocations = subprocess.check_output(
                    ['readelf', '-rW', str(library)], text=True)
                for line in symbols.splitlines():
                    fields = line.split()
                    if len(fields) < 8 or not fields[0].endswith(':'):
                        continue
                    name = fields[7].split('@', 1)[0]
                    if name in private and fields[4:7] != ['WEAK', 'DEFAULT', 'UND']:
                        raise RuntimeError(f'{library}: private SDK hook defined: {line.strip()}')
                    if name in public and fields[4:6] != ['GLOBAL', 'DEFAULT']:
                        raise RuntimeError(f'{library}: public SDK binding hidden: {line.strip()}')
                for symbol in required:
                    if not re.search(r'R_X86_64_(?:GLOB_DAT|JUMP_SLOT)\s+\S+\s+'
                                     + re.escape(symbol) + r'(?:\s|$)', relocations):
                        raise RuntimeError(f'{library}: public {symbol} has no interposable GOT/PLT relocation')


if __name__ == '__main__':
    main()
