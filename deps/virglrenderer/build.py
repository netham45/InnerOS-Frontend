#!/usr/bin/env python3
"""Build the pinned, UNPATCHED virglrenderer 1.2.0 plus its stock render server (usage: build.py ps5 | host [--platforms=V --name=DIR]).

Stock vrend (guest virgl GL) and stock vkr (guest Venus, through the stock render server on in-process threads) are what the compositor
embeds (compositor/src/gpu_host.c). Nothing in the virglrenderer tree is patched, wrapped or interposed: the build refuses to run when
any *.patch exists under deps/virglrenderer or deps/ps5/patches/virglrenderer, and the source is the tarball pinned (URL + sha256) in
deps/versions.lock.json.

ps5 (run through env/run; needs `deps/ps5/build.sh --only libepoxy` and the ps5compat library first) installs into build/ps5/sysroot,
host (native toolchain, for host tests) into build/stock-venus/install:
  lib/libvirglrenderer.a, libvirgl.a, libgallium.a, libmesa.a   the stock library and the convenience archives meson does not install
                                                                (repacked from thin archives)
  lib/libvirgl_render_server.a                                  stock server/*.c except main.c, plus ps5wl_render_server.c (the
                                                                thread body: render_server_main(--socket-fd=N))
  include/virgl/stock/                                          the stock internal headers + config.h
  include/ps5wl_render_server.h
  lib/pkgconfig/virglrenderer-embed.pc                          everything above (lld resolves archives order-independently), plus the include flags

The PS5 configuration has platforms=['egl']: stock meson enables vrend's EGL winsys (HAVE_EPOXY_EGL_H, ENABLE_GBM) only with epoxy EGL AND
libgbm (PS5 Mesa builds libgbm, deps/mesa/build.py). The console has no DRM node: virgl_gbm_init(-1) (no get_drm_fd callback) finds no
/dev/dri/renderD*, returns NULL, and vrend_winsys_init goes on to virgl_egl_init(NULL, surfaceless=true) = EGL_PLATFORM_SURFACELESS_MESA.
The host build uses platforms=auto (gbm) and the PS5 sysroot's EGL/KHR/Vulkan headers (the container has none; header-only vulkan.pc).
"""
import hashlib
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('ps5_deps', ROOT / 'deps/ps5/build.py')
ps5 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ps5)

SERVER_SOURCES = ['render_client.c', 'render_common.c', 'render_context.c', 'render_server.c',
                  'render_socket.c', 'render_state.c', 'render_worker.c']
LIB_OPTIONS = ['-Dvenus=true', '-Drender-server-worker=thread', '-Ddrm-renderers=[]', '-Dvideo=false',
               '-Dtests=false', '-Dfuzzer=false', '-Dvalgrind=false', '-Dtracing=none']
HOST = ROOT / 'build/stock-venus'
HOST_PLATFORMS = 'auto'


def refuse_patches():
    found = sorted(list((ROOT / 'deps/virglrenderer').rglob('*.patch')) +
                   list((ROOT / 'deps/ps5/patches/virglrenderer').rglob('*.patch')))
    if found:
        raise SystemExit('virglrenderer must be built unpatched; remove: ' + ' '.join(map(str, found)))


def repack(built, dest):
    """meson builds the internal libraries as thin archives (members are paths relative to the archive): install a self-contained one."""
    ar = os.environ.get('AR_TOOL', 'ar')
    with open(built, 'rb') as f:
        thin = f.read(8) == b'!<thin>\n'
    if not thin:
        shutil.copyfile(built, dest)
        return
    members = subprocess.run([ar, 't', str(built)], check=True, capture_output=True, text=True).stdout.split()
    objects = [str((built.parent / m).resolve()) for m in members]
    dest.unlink(missing_ok=True)
    ps5.run([ar, 'rcs', dest, *objects])


def install_stock_headers(src, binary, prefix):
    stock = prefix / 'include/virgl/stock'
    if stock.exists():
        shutil.rmtree(stock)
    for tree in (src, binary):
        for sub in ('server', 'src'):
            base = tree / sub
            if not base.is_dir():
                continue
            for header in base.rglob('*.h'):
                dest = stock / header.relative_to(tree)
                dest.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(header, dest)
    shutil.copyfile(binary / 'config.h', stock / 'config.h')


def server_library(src, binary, prefix, compiler, archiver, ranlib, extra, work):
    includes = [binary / 'server', src / 'server', src / 'src/gallium/include', src / 'src/gallium/auxiliary',
                src / 'src/gallium/auxiliary/util', binary, src, binary / 'src', src / 'src', src / 'src/venus',
                src / 'src/drm', binary / 'src/mesa', src / 'src/mesa', src / 'src/mesa/compat', src / 'src/mesa/pipe',
                src / 'src/mesa/util', binary / 'src/gallium', ROOT / 'deps/virglrenderer']
    work.mkdir(parents=True, exist_ok=True)
    objects = []
    sources = [src / 'server' / name for name in SERVER_SOURCES] + [ROOT / 'deps/virglrenderer/ps5wl_render_server.c']
    for source in sources:
        obj = work / (source.stem + '.o')
        ps5.run([compiler, '-std=gnu11', '-O2', '-fPIC', '-fvisibility=hidden', '-fno-strict-aliasing',
                 '-D_FILE_OFFSET_BITS=64', '-imacros', binary / 'config.h', '-DHAVE_CONFIG_H=1', *extra,
                 *[f'-I{p}' for p in includes], '-c', source, '-o', obj])
        objects.append(obj)
    library = prefix / 'lib/libvirgl_render_server.a'
    library.unlink(missing_ok=True)
    ps5.run([archiver, 'rcs', library, *objects])
    ps5.run([ranlib, library])
    shutil.copyfile(ROOT / 'deps/virglrenderer/ps5wl_render_server.h', prefix / 'include/ps5wl_render_server.h')


def embed_pc(prefix, requires, tail):
    version = ps5.PINS['virglrenderer']['version']
    (prefix / 'lib/pkgconfig').mkdir(parents=True, exist_ok=True)
    (prefix / 'lib/pkgconfig/virglrenderer-embed.pc').write_text(
        f'prefix={prefix}\nlibdir=${{prefix}}/lib\nincludedir=${{prefix}}/include\ns=${{includedir}}/virgl/stock\n\n'
        f'Name: virglrenderer-embed\nDescription: stock virglrenderer {version} + render server objects (no main)\n'
        f'Version: {version}\nRequires.private: {requires}\n'
        'Libs: -L${libdir} -lvirgl_render_server -lvirglrenderer -lvirgl -lgallium -lmesa'
        f'{tail}\n'
        'Cflags: -I${includedir} -I${includedir}/virgl -I${s}/server -I${s}/src -I${s}/src/venus -I${s}/src/mesa '
        '-I${s}/src/mesa/compat -I${s}/src/mesa/pipe -I${s}/src/mesa/util -I${s}/src/gallium/include '
        '-I${s}/src/gallium/auxiliary -I${s}/src/gallium/auxiliary/util -I${s}/src -imacros ${s}/config.h -DHAVE_CONFIG_H=1\n')


def build_ps5():
    if os.environ.get('PS5WL_BUILD_ENV') != '1':
        raise SystemExit('Use deps/virglrenderer/build.sh ps5 (inside env/run)')
    prefix = ps5.PREFIX
    for name in ('epoxy', 'vulkan', 'ps5compat', 'gbm', 'libdrm'):
        if not (prefix / 'lib/pkgconfig' / f'{name}.pc').is_file():
            raise SystemExit(f'PS5 sysroot lacks {name}.pc: build deps/ps5 and deps/mesa ps5 (libgbm, vulkan) first')
    ps5.ENV['PATH'] = str(ROOT / 'build/host/sysroot/bin') + os.pathsep + ps5.ENV['PATH']
    # The stock meson also links vtest/virgl_test_server (unconditionally); proxy_server.c there needs waitid, which libps5compat provides.
    ps5.meson('virglrenderer', LIB_OPTIONS + ['-Dplatforms=egl', '-Dc_link_args=-lps5compat'])
    src = ps5.BUILD / 'sources/virglrenderer'
    binary = ps5.BUILD / 'deps/virglrenderer'
    os.environ['AR_TOOL'] = 'prospero-ar'
    for lib, built in (('libvirgl.a', 'src/libvirgl.a'), ('libgallium.a', 'src/gallium/libgallium.a'),
                       ('libmesa.a', 'src/mesa/libmesa.a')):
        repack(binary / built, prefix / 'lib' / lib)
    install_stock_headers(src, binary, prefix)
    server_library(src, binary, prefix, 'prospero-clang', 'prospero-ar', 'prospero-ranlib',
                   [f'-I{prefix}/include/libepoll-shim'],  # render_worker.c includes <sys/signalfd.h>: epoll-shim's
                   ps5.BUILD / 'deps/virglrenderer-server')
    embed_pc(prefix, 'epoxy vulkan gbm libdrm epoll-shim ps5compat', '')
    print('virglrenderer: installed successfully', flush=True)


def host_meson(name, src, options, targets=()):
    binary = HOST / 'deps' / name
    args = ['meson', 'setup', binary, src, '--prefix', HOST / 'install', '--libdir=lib', '--default-library=static',
            '--wrap-mode=nofallback', '-Db_staticpic=true']
    if (binary / 'meson-private/coredata.dat').exists():
        args.append('--reconfigure')
    ps5.run(args + options)
    if targets:
        ps5.run(['ninja', '-C', binary, '-j', ps5.JOBS, *targets])
    else:
        ps5.run(['meson', 'compile', '-C', binary, '-j', ps5.JOBS])
        ps5.run(['meson', 'install', '-C', binary, '--no-rebuild'])
    return binary


def host_source(name):
    archive = ps5.download(name)
    pin = ps5.PINS[name]
    destination = HOST / 'sources' / name
    stamp = destination / '.ps5wl-source'
    identity = hashlib.sha256(archive.read_bytes()).hexdigest()
    if not stamp.exists() or stamp.read_text() != identity:
        shutil.rmtree(destination, ignore_errors=True)
        work = HOST / 'sources' / (name + '.extract')
        shutil.rmtree(work, ignore_errors=True)
        work.mkdir(parents=True)
        with tarfile.open(archive) as tar:
            tar.extractall(work, filter='data')
        (work / pin['source_dir']).rename(destination)
        shutil.rmtree(work)
        stamp.write_text(identity)
    return destination


def build_host():
    prefix = HOST / 'install'
    for sub in ('EGL', 'KHR', 'vulkan', 'vk_video'):
        # The build container has no EGL/Vulkan development headers: use the pinned set already in the PS5 sysroot.
        origin = ps5.PREFIX / 'include' / sub
        if not origin.is_dir():
            raise SystemExit(f'{origin} missing: build the PS5 sysroot (deps/mesa ps5) first')
        shutil.copytree(origin, prefix / 'include' / sub, dirs_exist_ok=True)
    (prefix / 'lib/pkgconfig').mkdir(parents=True, exist_ok=True)
    (prefix / 'lib/pkgconfig/vulkan.pc').write_text(
        f'prefix={prefix}\nincludedir=${{prefix}}/include\n\nName: vulkan\n'
        'Description: Vulkan headers (pinned Mesa 26.2 set); no link library, see deps/virglrenderer/build.py\n'
        'Version: 1.4.354\nCflags: -I${includedir}\n')
    env = dict(os.environ, PKG_CONFIG_PATH=str(prefix / 'lib/pkgconfig') + os.pathsep + os.environ.get('PKG_CONFIG_PATH', ''))
    ps5.ENV.clear()
    ps5.ENV.update(env)
    host_meson('libepoxy', host_source('libepoxy'),
               [f'-Dc_args=-I{prefix}/include', '-Dglx=no', '-Degl=yes', '-Dx11=false', '-Dtests=false', '-Ddocs=false'])
    src = host_source('virglrenderer')
    # Libraries only: the stock executables (render server, vtest) need a Vulkan loader the container does not have; tests supply theirs.
    binary = host_meson('virglrenderer', src, LIB_OPTIONS + ['-Dplatforms=' + HOST_PLATFORMS],
                        ['src/libvirglrenderer.a', 'src/libvirgl.a', 'src/gallium/libgallium.a', 'src/mesa/libmesa.a'])
    (prefix / 'include/virgl').mkdir(parents=True, exist_ok=True)
    shutil.copyfile(src / 'src/virglrenderer.h', prefix / 'include/virgl/virglrenderer.h')
    shutil.copyfile(binary / 'src/virgl-version.h', prefix / 'include/virgl/virgl-version.h')
    for lib, built in (('libvirglrenderer.a', 'src/libvirglrenderer.a'), ('libvirgl.a', 'src/libvirgl.a'), ('libgallium.a', 'src/gallium/libgallium.a'),
                       ('libmesa.a', 'src/mesa/libmesa.a')):
        repack(binary / built, prefix / 'lib' / lib)
    install_stock_headers(src, binary, prefix)
    server_library(src, binary, prefix, 'gcc', 'ar', 'ranlib', ['-pthread'], HOST / 'deps/virglrenderer-server')
    embed_pc(prefix, 'epoxy vulkan gbm libdrm', ' -lm -lpthread')
    print('virglrenderer: installed successfully', flush=True)


def main():
    global HOST, HOST_PLATFORMS
    argv = sys.argv[1:]
    if argv[:1] == ['host']:
        # host [--platforms=VALUE --name=DIR]: a second install under build/DIR with other platforms (the host test's platforms=[] mutant)
        for extra in argv[1:]:
            key, _, value = extra.partition('=')
            if key == '--platforms' and value:
                HOST_PLATFORMS = value
            elif key == '--name' and value:
                HOST = ROOT / 'build' / value
            else:
                raise SystemExit(__doc__)
    elif argv not in (['ps5'],):
        raise SystemExit(__doc__)
    refuse_patches()
    {'ps5': build_ps5, 'host': build_host}[argv[0]]()


if __name__ == '__main__':
    main()
