#!/usr/bin/env python3
"""Build pinned pacbrew RADV, Venus payloads and host Vulkan stand-ins."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import urllib.request

ROOT = Path(__file__).resolve().parents[2]
BASE = ROOT / 'build/mesa'
CACHE = ROOT / '.cache/deps'
PINS = {p['name']: p for p in json.loads((ROOT / 'deps/versions.lock.json').read_text())['dependencies']}
JOBS = os.environ.get('JOBS', str(min(os.cpu_count() or 1, 12)))


def run(args, env=None, cwd=None):
    print('+', ' '.join(map(str, args)), flush=True)
    subprocess.run(list(map(str, args)), check=True, env=env, cwd=cwd)


def fetch(name):
    pin = PINS[name]
    CACHE.mkdir(parents=True, exist_ok=True)
    archive = CACHE / pin['archive']
    if not archive.exists():
        temporary = archive.with_suffix(archive.suffix + '.partial')
        with urllib.request.urlopen(pin['url'], timeout=120) as response, temporary.open('wb') as output:
            shutil.copyfileobj(response, output)
        temporary.replace(archive)
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()
    if digest != pin['sha256']:
        raise RuntimeError(f'{archive}: SHA256 {digest}, expected {pin["sha256"]}')
    return archive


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
                     ROOT / 'deps/mesa/ps5_syncfd.h'] if driver == 'radv' else [])
    scanout_headers = ([ROOT / 'gpu-server/include/ps5wl_venus_direct.h']
                       if driver == 'radv' else [])
    if driver == 'venus':
        patches += sorted((ROOT / 'deps/mesa/venus-patches').glob('*.patch'))
    digest = hashlib.sha256(fetch('mesa').read_bytes() +
                            b''.join(p.read_bytes() for p in patches + syncfd_files +
                                     scanout_headers)).hexdigest()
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


def audit_profile_dso(library, soname, needed, census, route, mmap_binding=False):
    """Fail closed if the shipped DSO cannot reach the root's entry points (census events, process allocator)."""
    symbols = subprocess.check_output(['readelf', '-WsW', str(library)], text=True)
    dynamic = subprocess.check_output(['readelf', '--dyn-syms', '-W', str(library)], text=True)
    relocations = subprocess.check_output(['readelf', '-rW', str(library)], text=True)
    elf_dynamic = subprocess.check_output(['readelf', '-dW', str(library)], text=True)
    heap = ('malloc', 'calloc', 'realloc', 'free')
    events = ['ps5wl_alloc_site_dso_event'] if census else []
    # route: the heap entry points are the payload's process allocator, and no SDK heap import may remain
    heap_bindings = tuple('ps5wl_' + name for name in heap) if route else heap
    mmap_binding = mmap_binding and census
    # LLD garbage-collects wrappers for APIs absent from this DSO. RADV
    # imports the heap functions but never mmap/munmap; Gallium and libGL
    # really do use both and MUST retain their census wrappers.
    wrappers = heap + tuple(
        name for name in ('mmap', 'munmap')
        if census and re.search(r'\s' + name + r'(?:@|\s|$)', dynamic))
    for name in wrappers:
        if not re.search(r'\b(?:LOCAL|GLOBAL)\s+DEFAULT\s+\d+\s+__wrap_'
                         + name + r'(?:\s|$)', symbols):
            raise RuntimeError(f'{library}: missing linked __wrap_{name}')
    for event in events:
        if not re.search(r'\bGLOBAL\s+DEFAULT\s+UND\s+' + event + r'(?:\s|$)', dynamic):
            raise RuntimeError(f'{library}: root event must be strong GLOBAL UND in .dynsym')
        if not re.search(r'R_X86_64_(?:GLOB_DAT|JUMP_SLOT)\s+\S+\s+'
                         + event + r'(?:\s|$)', relocations):
            raise RuntimeError(f'{library}: root event has no dynamic binding relocation')
    if not re.search(r'\(SONAME\)\s+Library soname: \[' + re.escape(soname) + r'\]', elf_dynamic):
        raise RuntimeError(f'{library}: unexpected SONAME (expected {soname})')
    actual_needed = re.findall(r'\(NEEDED\)\s+Shared library: \[([^\]]+)\]', elf_dynamic)
    if actual_needed != needed:
        raise RuntimeError(f'{library}: DT_NEEDED changed: {actual_needed}, expected {needed}')
    for name in heap_bindings:
        if not re.search(r'\bGLOBAL\s+DEFAULT\s+UND\s+' + name + r'(?:\s|$)', dynamic):
            raise RuntimeError(f'{library}: missing allocator import {name}')
        if not re.search(r'R_X86_64_(?:GLOB_DAT|JUMP_SLOT)\s+\S+\s+'
                         + name + r'(?:\s|$)', relocations):
            raise RuntimeError(f'{library}: allocator {name} has no dynamic binding relocation')
    if route:
        for name in heap + ('posix_memalign', 'aligned_alloc', 'memalign', 'malloc_usable_size'):
            if re.search(r'\bUND\s+' + name + r'(?:@\S*)?(?:\s|$)', dynamic):
                raise RuntimeError(f'{library}: SDK allocator import {name} left beside the process allocator')
    heap_bindings = (*events, *heap_bindings)
    if mmap_binding:
        # Gallium's mmap is DEFINED, not UND. It must still use an
        # interposable GLOB_DAT: __real_mmap then reaches the host's public
        # binding rather than Gallium's SDK-private NULL-hook stub.
        if not re.search(r'\bGLOBAL\s+DEFAULT\s+\d+\s+mmap(?:\s|$)', dynamic):
            raise RuntimeError(f'{library}: Gallium mmap is not public')
        if not re.search(r'R_X86_64_GLOB_DAT\s+\S+\s+mmap(?:\s|$)', relocations):
            raise RuntimeError(f'{library}: Gallium mmap is not interposable')
        # A defined public mmap and a GOT slot alone do not establish that
        # Gallium's callers reach the profiling wrapper. Require a caller in
        # the linked output, not merely the object pulled into every DSO.
        with subprocess.Popen(['objdump', '-dW', str(library)],
                              stdout=subprocess.PIPE, text=True) as disassembly:
            wrapped_calls = sum(bool(re.search(r'\bcallq?\s+.*<__wrap_mmap(?:\+0x[0-9a-f]+)?>', line))
                                for line in disassembly.stdout)
            if disassembly.wait():
                raise RuntimeError(f'{library}: objdump disassembly failed')
        if not wrapped_calls:
            raise RuntimeError(f'{library}: no linked Gallium call to __wrap_mmap')
        print(f'Gallium mmap wrapper caller sites: {wrapped_calls}', flush=True)
    print(f'profile DSO link audit: {library}', flush=True)
    for line in elf_dynamic.splitlines():
        if '(SONAME)' in line or '(NEEDED)' in line:
            print(line, flush=True)
    for line in dynamic.splitlines():
        if any(re.search(r'\s' + re.escape(name) + r'(?:\s|$)', line)
               for name in (*heap_bindings, *(['mmap'] if mmap_binding else []))):
            print(line, flush=True)
    for line in relocations.splitlines():
        if any(re.search(r'\s' + re.escape(name) + r'(?:\s|$)', line)
               for name in (*heap_bindings, *(['mmap'] if mmap_binding else []))):
            print(line, flush=True)
    for line in symbols.splitlines():
        if re.search(r'\s__wrap_(?:malloc|calloc|realloc|free|posix_memalign|aligned_alloc|memalign|malloc_usable_size|mmap|munmap)(?:\s|$)', line):
            print(line, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('target', choices=['tools', 'host', 'host-model', 'ps5', 'prepare', 'headers-ps5'])
    parser.add_argument('--driver', choices=['radv', 'venus', 'lavapipe'], default='radv')
    parser.add_argument('--profile-dso-alloc', action='store_true',
                        help='PS5 RADV/Zink only: isolated Mesa DSO allocation-site (census) build')
    parser.add_argument('--process-alloc', action='store_true',
                        help='PS5 RADV/Zink only: isolated Mesa DSOs whose malloc family is the payload\'s process allocator '
                             '(-Dprocess_alloc=true compositor); with --profile-dso-alloc also census-instrumented')
    args = parser.parse_args()
    alloc_dso = args.profile_dso_alloc or args.process_alloc
    if alloc_dso and (args.target != 'ps5' or args.driver != 'radv'):
        parser.error('--profile-dso-alloc / --process-alloc require ps5 --driver=radv')
    if os.environ.get('PS5WL_BUILD_ENV') != '1':
        raise SystemExit('Run through env/run deps/mesa/build.sh TARGET')
    if args.driver == 'lavapipe':
        run(['python3', ROOT / 'deps/mesa/lavapipe.py', args.target])
        return
    src, digest = prepare(args.driver)
    if args.target == 'ps5' and args.driver == 'radv':
        # The in-process GL producer resolves the gpud direct-pool allocator
        # at runtime; the SDK cannot link Mesa back against the gpud archive.
        # -iquote wins over the stale header installed in the sysroot by an
        # earlier gpud install; Mesa must see the source tree's allocation ABI.
        options_scanout = '-DPS5WL_PS5_SCANOUT=1 -iquote ' + str(ROOT / 'gpu-server/include')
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
    env.setdefault('CC', 'clang')
    env.setdefault('CXX', 'clang++')
    common = ['-Dgallium-drivers=', '-Dplatforms=', '-Dglx=disabled', '-Degl=disabled',
              '-Dgbm=disabled', '-Dopengl=false', '-Dgles1=disabled', '-Dgles2=disabled',
              '-Dvalgrind=disabled', '-Dlibunwind=disabled', '-Dzstd=disabled',
              '-Dexpat=disabled', '-Dxmlconfig=disabled', '-Dbuild-tests=false',
              '-Dvulkan-layers=', '-Dvideo-codecs=']
    if args.target == 'tools':
        binary = configure('tools', src, common + ['-Dvulkan-drivers=', '-Dmesa-clc=enabled',
                            '-Dinstall-mesa-clc=true', '-Dllvm=enabled', '-Dshared-llvm=enabled',
                            '-Dspirv-tools=enabled'], env)
        run(['meson', 'compile', '-C', binary, '-j', JOBS,
             'src/compiler/clc/mesa_clc', 'src/compiler/spirv/vtn_bindgen2'], env=env)
        return
    target = 'host' if args.target == 'host-model' else args.target
    dependencies = ROOT / 'build' / target / 'sysroot'
    alloc_name = ('ps5-process-alloc-census' if args.process_alloc and args.profile_dso_alloc else
                  'ps5-process-alloc' if args.process_alloc else
                  'ps5-alloc-site' if args.profile_dso_alloc else None)
    prefix = (BASE / alloc_name / 'sysroot' if alloc_name else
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
    if args.target == 'host-model':
        if args.driver != 'radv':
            parser.error('host-model requires --driver=radv')
        options += ['-Dvulkan-drivers=amd', '-Dradv-winsys=ps5', '-Dllvm=disabled',
                    '-Dradv-build-id=' + digest[:40]]
    elif target == 'ps5':
        options += ['--cross-file', ROOT / 'build/ps5/cross.ini', '--native-file',
                    ROOT / 'build/ps5/native.ini', '-Dllvm=disabled',
                    '-Dcpp_args=-I' + str(dependencies / 'include')]
        if args.profile_dso_alloc:
            # return_address(1) in the linked wrapper needs Mesa callers to
            # keep a frame chain; no production build option changes.
            frame = ' -fno-omit-frame-pointer -fno-optimize-sibling-calls'
            options[-1] += frame
            options += ['-Dc_args=' + frame.strip()]
        # ELF dependencies of libEGL/libGL (libgallium) and of libgallium
        # (RADV) live beside the compositor under /data/ps5wl. RUNPATH is
        # useful to other ELF loaders, but PS5 SDK rtld ignores it for nested
        # DT_NEEDED (probes/audio P8). The native virgl launcher therefore
        # supplies LD_LIBRARY_PATH=/data/ps5wl; no guest setting is needed.
        options += ['-Dc_link_args=-Wl,-rpath,/data/ps5wl',
                    '-Dcpp_link_args=-Wl,-rpath,/data/ps5wl']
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
                        '-Dvulkan-drivers=amd', '-Dradv-winsys=ps5',
                        '-Dradv-build-id=' + digest[:40]]
            options = [x for x in options if not isinstance(x, str) or
                       not x.startswith(('-Dc_args=', '-Dcpp_args='))]
            options += ['-Dc_args=' + (frame.strip() + ' ' if args.profile_dso_alloc else '') +
                        options_scanout,
                        '-Dcpp_args=-I' + str(dependencies / 'include') +
                        (frame if args.profile_dso_alloc else '') + ' ' + options_scanout]
    else:
        drivers = 'virtio,swrast' if args.driver == 'venus' else 'swrast'
        options += ['-Dvulkan-drivers=' + drivers, '-Dllvm=enabled', '-Dshared-llvm=enabled']
    name = (alloc_name if alloc_name else
            'host-model' if args.target == 'host-model' else
            target + '-venus' if args.driver == 'venus' else target)
    binary = configure(name, src, options, env)
    if alloc_dso:
        # Do not apply --wrap to the compositor executable or to Meson's
        # native compiler checks. Inject a PIC object into shared Mesa links
        # alone. The root entry points remain strong UND until the root loader binds them.
        wrapper = binary / 'ps5_alloc_dso_wrap.o'
        sdk = Path(env.get('PS5_PAYLOAD_SDK', ROOT / '.sdk'))
        run([sdk / 'bin/prospero-clang', '-c', '-O2', '-fPIC',
             '-fno-omit-frame-pointer', '-fno-optimize-sibling-calls',
             f'-DPS5WL_DSO_CENSUS={int(args.profile_dso_alloc)}', f'-DPS5WL_DSO_ROUTE={int(args.process_alloc)}',
             ROOT / 'deps/mesa/ps5_alloc_dso_wrap.c', '-o', wrapper], env=env)
        env['PS5WL_MESA_ALLOC_DSO_WRAP'] = str(wrapper)
        env['PS5WL_MESA_ALLOC_DSO_WRAP_NAMES'] = ','.join(
            ['malloc', 'calloc', 'realloc', 'free', 'posix_memalign', 'aligned_alloc', 'memalign'] +
            (['malloc_usable_size'] if args.process_alloc else []) +
            (['mmap', 'munmap'] if args.profile_dso_alloc else []))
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
            # The console-proven lavapipe ICD also defines SDK public
            # dl*/mmap wrappers with weak private hooks. They work because
            # public calls have interposable GOT/PLT bindings: the native
            # payload's initialized wrappers take precedence at runtime.
            gallium_files = list((prefix / 'lib').glob('libgallium-*.so'))
            if len(gallium_files) != 1:
                raise RuntimeError(f'expected one Gallium DSO, found {gallium_files}')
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
        if alloc_dso:
            sdk_needed = ['libkernel_web.sprx', 'libSceLibcInternal.sprx']
            gallium_name = gallium_files[0].name
            mode = dict(census=args.profile_dso_alloc, route=args.process_alloc)
            audit_profile_dso(prefix / 'lib/libvulkan.so.1.4.354', 'libvulkan.so.1',
                              ['libSceAgc.sprx', 'libSceAgcDriver.sprx',
                               'libSceVideoOut.sprx', *sdk_needed], **mode)
            audit_profile_dso(gallium_files[0], gallium_name,
                              ['libvulkan.so.1', *sdk_needed], mmap_binding=True, **mode)
            for file, soname in (
                    ('libEGL.so.1.0.0', 'libEGL.so.1'),
                    ('libGL.so.1.2.0', 'libGL.so.1'),
                    ('libGLESv1_CM.so.1.1.0', 'libGLESv1_CM.so.1'),
                    ('libGLESv2.so.2.0.0', 'libGLESv2.so.2')):
                audit_profile_dso(prefix / 'lib' / file, soname,
                                  [gallium_name, *sdk_needed], **mode)


if __name__ == '__main__':
    main()
