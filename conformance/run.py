#!/usr/bin/env python3
"""Run dEQP (VK-GL-CTS) groups against a host renderer directly and through our gpud.

  conformance/run.py MODE SUITE [--filter PREFIX|REGEX ...] [--caselist FILE] [--jobs N] [--batch N] [--out DIR]

MODE   gles-direct  GLES client (deqp-gles*) on Mesa Zink over lavapipe, no gpud (baseline)
       gles-gpud    GLES client on Mesa virgl (vtest winsys, gpud dialect) -> gpud-host -> vrend -> Zink -> lavapipe
                    (--inplace: the console's route: gpud-host-inplace, resource backing = a shared "guest RAM" file attached with
                    ATTACH_RUNS, transfers = TRANSFER3D over that backing, no socket copies)
       vk-direct    deqp-vk on lavapipe directly (baseline)
       vk-gpud      deqp-vk on the Venus ICD over the vtest socket -> gpud-host -> vkr -> lavapipe
SUITE  gles2 | gles3 | gles31 | egl | vk
Results: DIR/results.tsv (case<TAB>status<TAB>detail), DIR/summary.txt; a case that passes directly but fails through gpud is ours
(conformance/compare.py).  Crashing/hanging cases are recorded as Crash/Timeout and the run resumes after them.
Setup (pinned sources, builds): conformance/setup.sh.
"""
import argparse, concurrent.futures, json, os, stat, re, shutil, signal, socket, subprocess, sys, tempfile, threading, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
C = ROOT / 'build/conformance'
CTS = C / 'cts'
BUILD = C / 'cts-build'
ZINK = C / 'mesa-zink/sysroot'
VIRGL = C / 'mesa-virgl/sysroot'
SYSROOT_LIB = ROOT / 'build/host/sysroot/lib'
DRM_LIB = ROOT / 'build/host/deps/libdrm'
VKLOADER = C / 'vkloader'    # a copy of the host's libvulkan.so.1: env/run's container has no Vulkan loader
LVP_ICD = ROOT / 'build/mesa/host-lavapipe/sysroot/share/vulkan/icd.d/lvp_icd.x86_64.json'
VENUS_ICD = ROOT / 'build/host/venus/share/vulkan/icd.d/virtio_icd.x86_64.json'
GPUD = Path(os.environ.get('GPUD_HOST', ROOT / 'build/gpud/host-virgl/gpud-host'))
GPUD_INPLACE = Path(os.environ.get('GPUD_INPLACE', ROOT / 'build/gpud/host-virgl-inplace-logfwd/gpud-host-inplace'))
GUEST_RAM_BYTES = 6 << 30    # sparse file: only touched pages cost anything

SUITES = {
    'gles2':  (BUILD / 'modules/gles2/deqp-gles2',   CTS / 'external/openglcts/data/gl_cts/data/mustpass/gles/aosp_mustpass/main/gles2-main.txt'),
    'gles3':  (BUILD / 'modules/gles3/deqp-gles3',   CTS / 'external/openglcts/data/gl_cts/data/mustpass/gles/aosp_mustpass/main/gles3-main.txt'),
    'gles31': (BUILD / 'modules/gles31/deqp-gles31', CTS / 'external/openglcts/data/gl_cts/data/mustpass/gles/aosp_mustpass/main/gles31-main.txt'),
    'egl':    (BUILD / 'modules/egl/deqp-egl',       None),
    'vk':     (BUILD / 'external/vulkancts/modules/vulkan/deqp-vk', CTS / 'external/vulkancts/mustpass/main/vk-default.txt'),
}


def libdirs(root):
    return [str(p) for p in (root / 'lib/x86_64-linux-gnu', root / 'lib') if p.is_dir()]


def mustpass_cases(listfile):
    """vk-default.txt names sub-lists; the others are case lists."""
    cases = []
    for line in Path(listfile).read_text().split('\n'):
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        if line.endswith('.txt') and '.' not in line[:-4].replace('-', '').replace('_', '') or line.endswith('.txt') and '/' not in line and not line.startswith(('dEQP', 'api', 'info')):
            sub = Path(listfile).parent / line
            if sub.is_file():
                cases += mustpass_cases(sub)
                continue
            sub = Path(listfile).parent / Path(listfile).stem / line
            if sub.is_file():
                cases += mustpass_cases(sub)
                continue
        cases.append(line)
    return cases


def server_env(base):
    env = dict(base)
    env.update(EGL_PLATFORM='surfaceless', PS5WL_GPUD_TEST_VIRGL='1', MESA_LOADER_DRIVER_OVERRIDE='zink',
               VK_ICD_FILENAMES=str(LVP_ICD), LIBGL_ALWAYS_SOFTWARE='1')
    env['LD_LIBRARY_PATH'] = ':'.join([str(VKLOADER), str(SYSROOT_LIB), str(DRM_LIB)] + libdirs(ZINK))
    return env


class Server:
    """One gpud-host per worker (own sockets), restarted if it dies."""
    def __init__(self, work, log, inplace=False, arm=True):
        # arm: wait for a GL client's RAMMAP (gpud inplace ready); a Venus client attaches no guest RAM, so the console build is just started
        self.work, self.log, self.proc, self.inplace, self.arm = Path(work), log, None, inplace, arm
        self.vt = self.work / 'vtest'
        self.guest_ram = self.work / 'guest-ram'

    def alive(self):
        return self.proc is not None and self.proc.poll() is None

    def start(self):
        self.stop()
        for p in (self.vt, self.work / 'render'):
            p.unlink(missing_ok=True)
        cmd = [str(GPUD), str(self.vt), str(self.work / 'render')]
        if self.inplace:
            with open(self.guest_ram, 'wb') as f:      # fresh zeroed "guest RAM" per server start
                f.truncate(GUEST_RAM_BYTES)
            cmd = [str(GPUD_INPLACE)] + cmd[1:] + [str(self.guest_ram)]
        mark = self.log.tell()
        self.proc = subprocess.Popen(cmd, env=server_env(os.environ),
                                     stdin=subprocess.DEVNULL, stdout=self.log, stderr=subprocess.STDOUT, start_new_session=True)
        end = time.monotonic() + 30
        while time.monotonic() < end:
            if self.proc.poll() is not None:
                raise RuntimeError('gpud-host exited at start')
            try:      # NOT a connect probe: a client that connects and leaves breaks gpud's first context
                if stat.S_ISSOCK(os.stat(self.vt).st_mode) and (not self.inplace or not self.arm or self.armed(mark)):
                    return
            except OSError:
                pass
            time.sleep(.05)
        raise RuntimeError('gpud-host did not open its socket' + (' / arm RAMMAP' if self.inplace else ''))

    def armed(self, mark):
        with open(self.log.name, 'rb') as f:
            f.seek(mark)
            return b'gpud inplace ready' in f.read()

    def stop(self):
        if self.proc is not None and self.proc.poll() is None:
            os.killpg(self.proc.pid, signal.SIGTERM)
            try:
                self.proc.wait(10)
            except subprocess.TimeoutExpired:
                os.killpg(self.proc.pid, signal.SIGKILL)
        self.proc = None


def client_env(mode, server):
    env = dict(os.environ)
    for k in ('VK_ICD_FILENAMES', 'LD_LIBRARY_PATH', 'MESA_LOADER_DRIVER_OVERRIDE', 'GALLIUM_DRIVER', 'VTEST_SOCKET_NAME', 'VN_DEBUG'):
        env.pop(k, None)
    env['EGL_PLATFORM'] = 'surfaceless'
    if mode == 'gles-direct':
        env.update(MESA_LOADER_DRIVER_OVERRIDE='zink', LIBGL_ALWAYS_SOFTWARE='1', VK_ICD_FILENAMES=str(LVP_ICD))
        env['LD_LIBRARY_PATH'] = ':'.join(libdirs(ZINK) + [str(VKLOADER), str(SYSROOT_LIB), str(DRM_LIB)])
    elif mode == 'gles-gpud':
        env.update(LIBGL_ALWAYS_SOFTWARE='1', GALLIUM_DRIVER='virpipe', VTEST_GPUD_DIALECT='1', VTEST_SOCKET_NAME=str(server.vt))
        if server.inplace:
            env['VTEST_GPUD_GUEST_RAM'] = str(server.guest_ram)
        env['LD_LIBRARY_PATH'] = ':'.join(libdirs(VIRGL) + [str(SYSROOT_LIB), str(DRM_LIB)])
    elif mode == 'vk-direct':
        env['VK_ICD_FILENAMES'] = str(LVP_ICD)
        env['LD_LIBRARY_PATH'] = ':'.join([str(VKLOADER), str(SYSROOT_LIB), str(DRM_LIB)] + libdirs(ZINK))
    elif mode == 'vk-gpud':
        env.update(VK_ICD_FILENAMES=str(VENUS_ICD), VN_DEBUG='vtest', VTEST_SOCKET_NAME=str(server.vt))
        env['LD_LIBRARY_PATH'] = ':'.join([str(VKLOADER), str(SYSROOT_LIB), str(DRM_LIB)] + libdirs(ZINK))
    return env


BEGIN = re.compile(r'^#beginTestCaseResult (\S+)')
END = re.compile(r'^#endTestCaseResult')
RESULT = re.compile(r'<Result StatusCode="([^"]+)">(.*?)</Result>|<Result StatusCode="([^"]+)"\s*/>')


def parse_qpa(path):
    """-> ({case: (status, detail)}, last_started_case_without_end_or_None)"""
    done, open_case = {}, None
    if not Path(path).exists():
        return done, None
    for line in Path(path).read_text(errors='replace').split('\n'):
        m = BEGIN.match(line)
        if m:
            open_case = m.group(1)
            continue
        if open_case:
            r = RESULT.search(line)
            if r:
                done[open_case] = (r.group(1) or r.group(3), (r.group(2) or '')[:240])
        if END.match(line) and open_case:
            done.setdefault(open_case, ('InternalError', 'no Result element'))
            open_case = None
    return done, open_case


def deqp_args(suite, mode, caselist, qpa):
    a = [f'--deqp-caselist-file={caselist}', f'--deqp-log-filename={qpa}', '--deqp-log-images=' + ('enable' if os.environ.get('DEQP_LOG_IMAGES') else 'disable'),
         '--deqp-log-shader-sources=' + ('enable' if os.environ.get('DEQP_LOG_IMAGES') else 'disable'), '--deqp-watchdog=disable', '--deqp-crashhandler=enable']
    if suite != 'vk':
        a += ['--deqp-surface-width=256', '--deqp-surface-height=256', '--deqp-surface-type=fbo', '--deqp-visibility=hidden',
              '--deqp-gl-config-name=rgba8888d24s8ms0' if suite != 'gles31' else '--deqp-gl-config-name=rgba8888d24s8ms0']
    else:
        a += ['--deqp-vk-device-id=1']
    return a


def run_batch(mode, suite, cases, wdir, server, tmo, idx):
    """tmo = seconds a single case may stay silent (no new bytes in the qpa log) before the process is killed."""
    exe, _ = SUITES[suite]
    cl, qpa = wdir / f'b{idx}.txt', wdir / f'b{idx}.qpa'
    cl.write_text('\n'.join(cases) + '\n')
    qpa.unlink(missing_ok=True)
    out = open(wdir / f'b{idx}.out', 'wb')
    timed_out = False
    proc = subprocess.Popen([str(exe)] + deqp_args(suite, mode, cl, qpa), cwd=exe.parent, env=client_env(mode, server),
                            stdout=out, stderr=subprocess.STDOUT, start_new_session=True)
    last_size, last_change = -1, time.monotonic()
    while proc.poll() is None:
        time.sleep(1)
        size = qpa.stat().st_size if qpa.exists() else 0
        if size != last_size:
            last_size, last_change = size, time.monotonic()
        elif time.monotonic() - last_change > tmo:
            timed_out = True
            os.killpg(proc.pid, signal.SIGKILL)
            proc.wait()
    out.close()
    done, open_case = parse_qpa(qpa)
    if open_case and open_case not in done:
        done[open_case] = ('Timeout' if timed_out else 'Crash', f'exit {proc.returncode}')
    return done


def worker(args, wid, queue, lock, results, total):
    wdir = Path(args.out) / f'w{wid}'
    wdir.mkdir(parents=True, exist_ok=True)
    gpud = args.mode.endswith('gpud')
    server = Server(wdir, open(wdir / 'gpud.log', 'ab'), args.inplace and args.mode in ('gles-gpud', 'vk-gpud'), arm=args.mode == 'gles-gpud') if gpud else None
    idx = 0
    while True:
        with lock:
            if not queue:
                break
            batch = [queue.pop(0) for _ in range(min(args.batch, len(queue)))]
        pending = batch
        while pending:
            if gpud and not server.alive():
                server.start()
            idx += 1
            done = run_batch(args.mode, args.suite, pending, wdir, server, args.timeout, idx)
            with lock:
                results.update(done)
                with open(Path(args.out) / 'results.jsonl', 'a') as jf:
                    for c, v in done.items():
                        jf.write(json.dumps([c, v[0], v[1]]) + '\n')
                print(f'[{len(results)}/{total}] w{wid} batch {idx}: {len(done)}/{len(pending)} cases'
                      + (f' (stopped at {[c for c, v in done.items() if v[0] in ("Crash", "Timeout")][-1:]})' if any(v[0] in ('Crash', 'Timeout') for v in done.values()) else ''),
                      flush=True)
            rest = [c for c in pending if c not in done]
            if len(rest) == len(pending):   # no progress at all: first case never started
                results[rest[0]] = ('InternalError', 'batch produced no result')
                rest = rest[1:]
            pending = rest
    if server:
        server.stop()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('mode', choices=['gles-direct', 'gles-gpud', 'vk-direct', 'vk-gpud'])
    ap.add_argument('suite', choices=list(SUITES))
    ap.add_argument('--filter', action='append', default=[], help='case-name prefix, or regex if it has regex characters; repeatable (OR)')
    ap.add_argument('--caselist', help='file with one case per line (default: the suite mustpass list)')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--batch', type=int, default=100)
    ap.add_argument('--timeout', type=int, default=60, help='seconds a case may stay silent before it is killed as Timeout')
    ap.add_argument('--out', required=True)
    ap.add_argument('--limit', type=int, default=0)
    ap.add_argument('--inplace', action='store_true', help='gles-gpud / vk-gpud on the console route (gpud-host-inplace, ATTACH_RUNS backing, TRANSFER3D; Venus attaches no guest RAM)')
    ap.add_argument('--resume', action='store_true', help='skip cases already in OUT/results.jsonl')
    args = ap.parse_args()
    if (args.mode.startswith('vk')) != (args.suite == 'vk'):
        ap.error('vk modes need suite vk and vice versa')
    exe, mp = SUITES[args.suite]
    if not exe.exists():
        sys.exit(f'{exe} is not built (conformance/setup.sh)')
    cases = mustpass_cases(args.caselist or mp)
    if args.filter:
        pats = [re.compile(f if re.search(r'[\\^$*+?()\[\]|]', f) else re.escape(f) + r'.*') for f in args.filter]
        cases = [c for c in cases if any(p.match(c) for p in pats)]
    if args.limit:
        cases = cases[:args.limit]
    args.out = str(Path(args.out).resolve())
    Path(args.out).mkdir(parents=True, exist_ok=True)
    print(f'{args.mode} {args.suite}: {len(cases)} cases, {args.jobs} jobs', flush=True)
    results = {}
    jl = Path(args.out) / 'results.jsonl'
    if args.resume and jl.exists():
        for line in jl.read_text().split('\n'):
            if line:
                c, st, d = json.loads(line)
                results[c] = (st, d)
        print(f'resuming: {len(results)} cases already have a result', flush=True)
    queue, lock = [c for c in cases if c not in results], threading.Lock()
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as ex:
        for f in [ex.submit(worker, args, i, queue, lock, results, len(cases)) for i in range(args.jobs)]:
            f.result()
    with open(Path(args.out) / 'results.tsv', 'w') as f:
        for c in cases:
            s, d = results.get(c, ('NotRun', ''))
            f.write(f'{c}\t{s}\t{d.replace(chr(9), " ").replace(chr(10), " ")}\n')
    counts = {}
    for c in cases:
        s = results.get(c, ('NotRun',))[0]
        counts[s] = counts.get(s, 0) + 1
    text = ' '.join(f'{k}={v}' for k, v in sorted(counts.items()))
    (Path(args.out) / 'summary.txt').write_text(text + '\n')
    print(text)


if __name__ == '__main__':
    main()
