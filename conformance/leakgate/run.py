#!/usr/bin/env python3
"""Host leak gate of the stock virglrenderer (the one compositor/src/gpu_host.c embeds) over host Zink over the RADV PS5 winsys host model.

  env/run python3 conformance/leakgate/run.py [--name NAME] [leakgate options]
      --mutant skip_ctx_destroy   the same load with ctx_destroy skipped: must FAIL
      --fresh                     a different shader set per iteration (new shaders on every run)
      --iters-a/--progs-a/--iters-b/--progs-b/--warm/--tol-pct   the load (defaults: 20 x 2000, 20 x 300, 1 warm-up, 1 %)
      --census                    run under the allocation-site census preload (diagnosis: live bytes per allocation site, symbolised)

What runs (conformance/leakgate/leakgate.c): compositor/src/gpu_host.c unmodified, driven through its struct lkl_gpu_host_ops by an in-process
"guest" that encodes the virgl command stream of game-sized shader work (see the file header).  The GL stack is the one of conformance/pmem.py:
Mesa Zink (build/mesa/host-zink) on the RADV host model (build/mesa/host-model); the stock virglrenderer is
build/stock-venus/install (deps/virglrenderer/build.sh host).  Exit status: the leakgate's (0 PASS, 1 FAIL, 2 setup error).

The binary is built in the pinned container (its glibc is the one the Mesa libraries were built for); the stock libraries were compiled on the host
with an older glibc, which links and runs fine against the container's newer one."""
import argparse, os, re, subprocess, sys, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
OUT = ROOT / 'build/leakgate'


def stack_root():
    """The tree that carries build/mesa and build/conformance (a worktree reaches it through its .cache symlink)."""
    cands = [Path(os.environ['LEAKGATE_STACK_ROOT'])] if os.environ.get('LEAKGATE_STACK_ROOT') else []
    cands += [ROOT, Path(os.path.realpath(ROOT / '.cache')).parent]
    for c in cands:
        if (c / 'build/mesa/host-zink/sysroot/lib').is_dir() and (c / 'build/mesa/host-model/sysroot/lib/libvulkan_radeon.so').exists():
            return c
    sys.exit('leakgate: no tree with build/mesa/host-zink and build/mesa/host-model (set LEAKGATE_STACK_ROOT)')


def need(path, what):
    if not Path(path).exists():
        sys.exit(f'leakgate: missing {what}: {path}')
    return Path(path)


def build(census):
    if os.environ.get('PS5WL_BUILD_ENV') != '1':
        sys.exit('leakgate: run through env/run (the GL stack is built for the pinned container)')
    OUT.mkdir(parents=True, exist_ok=True)
    stock = need(ROOT / 'build/stock-venus/install/lib/libvirglrenderer.a', 'stock virglrenderer (deps/virglrenderer/build.sh host)').parent.parent
    s = stock / 'include/virgl/stock'
    sr = stack_root()
    vulkan = need(sr / 'build/conformance/vkloader/libvulkan.so.1', 'Vulkan loader copy (conformance/setup.sh)')
    drm = need(sr / 'build/host/deps/libdrm/libdrm.so.2', 'libdrm')
    exe = OUT / 'leakgate'
    cs = ROOT / 'compositor/src'
    # gpu_host.c as the compositor builds it, with the (platform-neutral) files it calls: the image table and the guest-RAM window
    srcs = [HERE / 'leakgate.c', HERE / 'gbm_stub.c', cs / 'gpu_host.c', cs / 'gpu_image.c', cs / 'ram_window.c']
    deps = srcs + [*cs.glob('*.h'), cs / 'backend/ps5/zc_desc.h', *stock.glob('lib/*.a')]
    if not exe.exists() or exe.stat().st_mtime < max(p.stat().st_mtime for p in deps):
        cmd = ['gcc', '-O1', '-g', '-fno-omit-frame-pointer', '-Wall', '-Wextra', '-Wno-unused-parameter', '-rdynamic', '-pthread',
               f'-I{stock}/include', f'-I{stock}/include/virgl', f'-I{s}/src', f'-I{cs}', f'-I{sr}/build/host/sysroot/include/libdrm',
               '-o', str(exe), *map(str, srcs),
               f'-L{stock}/lib', '-Wl,--start-group', '-lvirgl_render_server', '-lvirglrenderer', '-lvirgl', '-lgallium', '-lmesa', '-lepoxy',
               '-Wl,--end-group', str(vulkan), str(drm), '-lm', '-ldl', '-lpthread']
        print('+', ' '.join(cmd), flush=True)
        subprocess.run(cmd, check=True)
    if census:
        so = OUT / 'heapsites.so'
        src = HERE / 'heapsites.c'
        if not so.exists() or so.stat().st_mtime < src.stat().st_mtime:
            subprocess.run(['gcc', '-shared', '-fPIC', '-O1', '-g', '-fno-omit-frame-pointer', '-o', str(so), str(src), '-ldl', '-lpthread'], check=True)
    return exe, sr


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter, allow_abbrev=False)
    ap.add_argument('--name', default=None, help='log / report name under build/leakgate (default: derived from the options)')
    ap.add_argument('--census', action='store_true', help='LD_PRELOAD conformance/leakgate/heapsites.so: per-site live bytes, dumped before and after the last destroy')
    a, rest = ap.parse_known_args()
    exe, sr = build(a.census)
    name = a.name or ('mutant' if '--mutant' in rest else 'gate') + ('-fresh' if '--fresh' in rest else '') + ('-census' if a.census else '')
    zink = sr / 'build/mesa/host-zink/sysroot/lib'
    icd = sr / 'build/mesa/host-model/sysroot/share/vulkan/icd.d/radeon_icd.x86_64.json'
    need(icd, 'RADV host model ICD manifest')
    env = dict(os.environ)
    env.pop('LIBGL_ALWAYS_SOFTWARE', None)
    env.update(EGL_PLATFORM='surfaceless', MESA_LOADER_DRIVER_OVERRIDE='zink', VK_ICD_FILENAMES=str(icd),
               MESA_SHADER_CACHE_DISABLE='true', MESA_GLSL_CACHE_DISABLE='true',
               # glibc's per-thread tcache keeps freed chunks counted as in use by mallinfo2: with it off the live-heap figure is exactly the live allocations
               GLIBC_TUNABLES='glibc.malloc.tcache_count=0',
               LD_LIBRARY_PATH=':'.join([str(sr / 'build/conformance/vkloader'), str(sr / 'build/host/sysroot/lib'), str(sr / 'build/host/deps/libdrm'), str(zink)]))
    if a.census:
        env['LD_PRELOAD'] = str(OUT / 'heapsites.so')
        env['HEAPSITES_OUT'] = str(OUT / f'{name}.sites')
    cmd = [str(exe), '--report', str(OUT / f'{name}.csv'), *rest]
    print('+', ' '.join(cmd), flush=True)
    log = OUT / f'{name}.log'
    t0 = time.monotonic()
    with open(log, 'w') as lf:
        p = subprocess.Popen(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace')
        errs = 0
        for line in p.stdout:
            lf.write(line)
            sys.stdout.write(line)
            sys.stdout.flush()
            if re.search(r'(?i)error|fail|assert|unsupported|not supported', line) and not line.startswith(('VERDICT', 'summary', 'Mesa: error: GL_INVALID_')):
                errs += 1
        rc = p.wait()
    print(f'leakgate: exit {rc} after {time.monotonic() - t0:.0f}s, {errs} diagnostic lines containing error/fail (log {log})')
    return rc


if __name__ == '__main__':
    sys.exit(main())
