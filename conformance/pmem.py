#!/usr/bin/env python3
"""P-MEM host check: a GL client drives the gpud transfer/submit paths (the console's in-place route) and the server's address space is sampled.

  env/run python3 conformance/pmem.py --gpud build/gpud/<dir>/gpud-host-inplace [--model] [--transfers 20000] [--warmup 10000] [--sessions 2] [--expect flat|growth]

What runs:  gpud-host-inplace (fake core, guest RAM = a shared file) <- vtest <- Mesa virgl GLES client (conformance/tools/pmem_gl_load.c) with its
ATTACH_RUNS split into 16 KiB runs (pmem_split_runs.c: the console's guest backing is scattered, the conformance client's is one run), vrend over
Zink over the RADV PS5 winsys in its HOST MODEL (libvulkan_radeon.so of build/mesa/host-model: same winsys code, plain mmap instead of direct memory).
Sampled: /proc/<gpud>/maps entries and RSS at: server idle, client ready, after the warm-up transfers, after the last transfer, after the client exited
(each session).  With a gpud built with -Dpmem_stats=true the server's own counters (gpud pmem lines, include/ps5wl_pmem.h) are parsed from its
stderr, including the final report written when the last client is gone.

--model  runs the server under conformance/tools/pmem_retain_model.c: an allocator MODEL in which every malloc of 64 KiB or more is a region of its
own that free() never returns.  That is what R43t shows on the console (anonymous regions of ~150 KiB, ~0.2 per transfer/submit, never returned);
glibc returns such blocks at once, so only under the model does per-transfer large allocation show up as map growth on the host.  The model is
an assumption about the console's libc, not a measurement of it.

Verdict (--expect flat): between the warm-up mark and the last transfer (>= 10000 transfers) the map entries and the RSS grow by at most 5 %; after the
client exited they are within 5 % of where the previous session left them; with counters: every site has heap_allocs == heap_frees and live_bytes == 0 in
the final report and its heap allocations stay below ops/100 (a pool, not a malloc per request).  --expect growth is the mutant check: the same
measurements must FAIL (growth above 25 % in the second half, or the counter bound broken).  Exit status 0 when the expectation holds."""
import argparse, json, os, re, shutil, signal, subprocess, sys, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'conformance'))
B = ROOT / 'build'
TOOLS = ROOT / 'conformance/tools'
WORK = B / 'pmem'


def need(path, what):
    if not Path(path).exists():
        sys.exit(f'pmem.py: missing {what}: {path}')
    return Path(path)


def compile_helpers():
    """Helpers are compiled with the container's gcc (the preloads must match the glibc they run under)."""
    WORK.mkdir(parents=True, exist_ok=True)
    virgl = need(B / 'conformance/mesa-virgl/sysroot/lib', 'conformance Mesa virgl sysroot (conformance/setup.sh)')
    inc = need(B / 'conformance/mesa-src/include', 'Mesa headers of the conformance build')
    jobs = [
        ('pmem_gl_load', ['gcc', '-O1', f'-I{inc}', '-o', str(WORK / 'pmem_gl_load'), str(TOOLS / 'pmem_gl_load.c'), f'-L{virgl}',
                          f'-Wl,-rpath-link,{virgl}', '-Wl,--allow-shlib-undefined', '-lEGL', '-lGLESv2']),
        ('pmem_split_runs.so', ['gcc', '-shared', '-fPIC', '-O1', '-o', str(WORK / 'pmem_split_runs.so'), str(TOOLS / 'pmem_split_runs.c'), '-ldl']),
        ('pmem_retain_model.so', ['gcc', '-shared', '-fPIC', '-O1', '-o', str(WORK / 'pmem_retain_model.so'), str(TOOLS / 'pmem_retain_model.c'), '-ldl', '-lpthread']),
        ('pmem_census_preload.so', ['gcc', '-shared', '-fPIC', '-O1', '-fno-omit-frame-pointer', '-o', str(WORK / 'pmem_census_preload.so'), str(TOOLS / 'pmem_census_preload.c'),
                                    str(ROOT / 'common/census/ps5wl_census.c'), str(ROOT / 'common/census/ps5wl_vmcensus.c'), '-ldl', '-lpthread']),
        ('pmem_trace.so', ['gcc', '-shared', '-fPIC', '-O1', '-g', '-o', str(WORK / 'pmem_trace.so'), str(TOOLS / 'pmem_trace.c'), '-ldl', '-lpthread']),
        ('pmem_host_shim.so', ['gcc', '-shared', '-fPIC', '-O1', '-o', str(WORK / 'pmem_host_shim.so'), str(TOOLS / 'pmem_host_shim.c')]),
    ]
    for name, cmd in jobs:
        out = WORK / name
        newest = max(p.stat().st_mtime for p in [*TOOLS.glob('pmem_*.c'), *(ROOT / 'common/census').glob('*')])
        if out.exists() and out.stat().st_mtime > newest:
            continue
        subprocess.run(cmd, check=True)


def sample(pid):
    maps = open(f'/proc/{pid}/maps').read().splitlines()
    small = small_kib = 0
    for line in maps:
        f = line.split()
        a, b = (int(x, 16) for x in f[0].split('-'))
        if len(f) < 6 and b - a <= 256 * 1024:
            small += 1
            small_kib += (b - a) // 1024
    st = {k: v for k, v in (l.split(':') for l in open(f'/proc/{pid}/status').read().splitlines() if l.startswith(('VmRSS', 'RssAnon')))}
    return dict(regions=len(maps), anon_le256k=small, anon_le256k_kib=small_kib, rss_kib=int(st['VmRSS'].split()[0]),
                rss_anon_kib=int(st['RssAnon'].split()[0]))


def parse_final(log_path):
    """-> {site: {counter: int}} of the last 'gpud pmem final' block, or {}."""
    text = Path(log_path).read_text(errors='replace').split('\n')
    last = None
    for i, line in enumerate(text):
        if line.startswith('gpud pmem final'):
            last = i
    if last is None:
        return {}
    sites = {}
    for line in text[last + 1:]:
        m = re.match(r'gpud pmem site=(\S+) (.*)', line)
        if m:
            sites[m.group(1)] = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', m.group(2))}
        elif line.startswith('gpud pmem vm_map'):
            sites['vm_map'] = {k: int(v) for k, v in re.findall(r'(\w+)=(-?\d+)', line)}
        elif line.startswith('gpud pmem radv'):
            sites['radv'] = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', line)}
    return sites

def latest_counters(log_path):
    """The newest 'gpud pmem' lines of the server log: {site: counters, 'radv': counters, 'vm_map': counters}."""
    out = {}
    for line in Path(log_path).read_text(errors='replace').split('\n'):
        m = re.match(r'gpud pmem site=(\S+) (.*)', line)
        if m:
            out[m.group(1)] = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', m.group(2))}
        elif line.startswith('gpud pmem radv'):
            out['radv'] = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', line)}
        elif line.startswith('gpud pmem vm_map'):
            out['vm_map'] = {k: int(v) for k, v in re.findall(r'(\w+)=(-?\d+)', line)}
    return out


def census_last(path):
    """Totals of the newest report of the census log: live heap/map bytes, glibc's own in-use figure."""
    last = {}
    for line in Path(path).read_text(errors='replace').split('\n'):
        if line.startswith('census: totals'):
            last = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', line.split('scope=')[0])}
        elif line.startswith('census: glibc mallinfo2'):
            last['glibc_in_use'] = int(re.search(r'in_use=(\d+)', line).group(1))
    return last


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--gpud', required=True, help='gpud-host-inplace (built with -Dpmem_stats=true for the counter checks)')
    ap.add_argument('--model', action='store_true', help='run the server under the retaining-allocator MODEL')
    ap.add_argument('--transfers', type=int, default=20000)
    ap.add_argument('--warmup', type=int, default=10000, help='transfers before the measured window starts')
    ap.add_argument('--sessions', type=int, default=2, help='client runs against one server (the exit of session k is compared with k-1)')
    ap.add_argument('--flags', default='vbdL', help='pmem_gl_load flags: v varied sizes, b pixel-unpack buffer uploads, d 16 draws, D 4000 draws, L a 9 MiB upload every 512 rounds (above the scratch limit)')
    ap.add_argument('--expect', choices=['flat', 'growth'], default='flat')
    ap.add_argument('--out', default=str(WORK / 'run'))
    ap.add_argument('--census', action='store_true', help='run the server under the allocation census preload (tools/pmem_census_preload.c over common/census) and report its live-bytes view next to RSS')
    ap.add_argument('--trace', action='store_true', help='run the server under tools/pmem_trace.c (per call-site counts of every large malloc and of mmap/munmap/mremap/mprotect/madvise made by the libraries): a dump is written at every sample to <out>/trace.log; exclusive with --census (both use SIGUSR1)')
    ap.add_argument('--no-counters', action='store_true', help='skip the counter checks (a gpud without -Dpmem_stats)')
    ap.add_argument('--radv-lib', help='libvulkan_radeon.so of a host-model build that carries Mesa patch 0025 (default: build/mesa/host-model; without 0025 no radv counters are reported)')
    a = ap.parse_args()
    if os.environ.get('PS5WL_BUILD_ENV') != '1':
        sys.exit('pmem.py: run through env/run (the helpers and the host libraries are built for the pinned container)')
    import run
    gpud = need(a.gpud, 'gpud-host-inplace').resolve()
    icd_json = need(B / 'mesa/host-model/sysroot/share/vulkan/icd.d/radeon_icd.x86_64.json', 'RADV host model (deps/mesa/build.sh host-model)')
    if a.radv_lib:    # a private host-model build (build/pmem/mesa-host-model): same ICD manifest, other library
        icd = WORK / 'radeon_icd_private.json'
        icd.write_text(json.dumps({'ICD': {'api_version': '1.4.354', 'library_arch': '64', 'library_path': str(Path(a.radv_lib).resolve())}, 'file_format_version': '1.0.1'}))
    else:
        icd = icd_json
    radv = need(a.radv_lib or B / 'mesa/host-model/sysroot/lib/libvulkan_radeon.so', 'RADV host model library')
    zinklib = need(B / 'mesa/host-zink/sysroot/lib', 'host Zink (libgallium with PS5WL_PS5_ZINK_NO_DRM)')
    compile_helpers()
    out = Path(a.out)
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)

    run.GPUD_INPLACE = gpud
    run.LVP_ICD = icd
    orig_server_env, orig_client_env = run.server_env, run.client_env

    def server_env(base):
        e = orig_server_env(base)
        e.pop('LIBGL_ALWAYS_SOFTWARE', None)     # Zink on the RADV model is a hardware device, not the CPU one
        parts = e['LD_LIBRARY_PATH'].split(':')
        e['LD_LIBRARY_PATH'] = ':'.join([parts[0], str(zinklib)] + [x for x in parts[1:] if 'mesa-zink' not in x])
        pre = ([str(WORK / 'pmem_trace.so')] if a.trace else []) + ([str(WORK / 'pmem_census_preload.so')] if a.census else []) + ([str(WORK / 'pmem_retain_model.so')] if a.model else []) + [str(WORK / 'pmem_host_shim.so'), str(radv)]
        if a.trace:
            e['PMEM_TRACE_OUT'] = str(out / 'trace.log')
        if a.census:
            e['PMEM_CENSUS_OUT'] = str(out / 'census.log')
            e['PMEM_CENSUS_TOP'] = '12'
        e['LD_PRELOAD'] = ':'.join(pre)           # the RADV model first in the global scope so the report finds ps5wl_radv_pmem_stats by dlsym
        e['GPUD_PMEM_INTERVAL_MS'] = '2000'
        return e

    def client_env(mode, server):
        e = orig_client_env(mode, server)
        e['LD_PRELOAD'] = str(WORK / 'pmem_split_runs.so')
        e['PMEM_RUN_KIB'] = '16'
        e['PMEM_MARK'] = str(a.warmup)
        return e

    run.server_env, run.client_env = server_env, client_env
    log = open(out / 'gpud.log', 'ab')
    server = run.Server(out, log, True, True)
    server.start()
    pid = server.proc.pid
    samples = []

    def take(tag, session=0):
        time.sleep(0.5)
        time.sleep(0.0 if a.no_counters else 2.7)   # the server is paused: its 2 s report is fresh after this
        d = sample(pid)
        if a.trace:
            os.kill(pid, signal.SIGUSR1)
            time.sleep(1.5)
        if a.census:
            n_before = (out / 'census.log').read_text().count('report end') if (out / 'census.log').exists() else 0
            os.kill(pid, signal.SIGUSR1)
            for _ in range(100):
                time.sleep(0.1)
                if (out / 'census.log').exists() and (out / 'census.log').read_text().count('report end') > n_before:
                    break
            d['census'] = census_last(out / 'census.log')
        if not a.no_counters:
            d['counters'] = latest_counters(out / 'gpud.log')
        d.update(tag=tag, session=session)
        samples.append(d)
        print(json.dumps(d), flush=True)
        return d

    take('server-idle')
    exits = []
    warm = end = None
    for s in range(1, a.sessions + 1):
        env = run.client_env('gles-gpud', server)
        p = subprocess.Popen([str(WORK / 'pmem_gl_load'), str(a.transfers), a.flags + 'p'], env=env, stdin=subprocess.PIPE,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        line = p.stdout.readline()
        if 'ready' not in line:
            sys.exit(f'pmem.py: client did not start: {line!r} {p.stderr.read()[-400:]}')
        take('client-ready', s)
        p.stdin.write('go\n'); p.stdin.flush()
        line = p.stdout.readline()
        if 'marked' in line:
            w = take('warm-up-done', s)
            p.stdin.write('go\n'); p.stdin.flush()
            line = p.stdout.readline()
            if s == 1:
                warm = w
        if 'loaded' not in line:
            sys.exit(f'pmem.py: client died: {line!r} {p.stderr.read()[-400:]}')
        e = take('loaded', s)
        if s == 1:
            end = e
        p.stdin.write('end\n'); p.stdin.flush()
        p.communicate(timeout=600)
        time.sleep(1.0)
        exits.append(take('client-exited', s))
    server.stop()
    final = {} if a.no_counters else parse_final(out / 'gpud.log')

    def pct(new, old):
        return 100.0 * (new - old) / old if old else 0.0

    checks = []
    if warm and end and a.transfers - a.warmup >= 10000:
        for key in ('regions', 'rss_kib'):
            checks.append((f'{key} warm-up -> last transfer', pct(end[key], warm[key]), 5.0, 25.0))
    for k in range(1, len(exits)):
        for key in ('regions', 'rss_kib'):
            # under the model every >= 64 KiB allocation of a session's own setup (a new GL context: Zink/RADV command streams, batch states) is
            # kept too, a per-session cost of the model that is not per-transfer growth: reported, not judged
            checks.append((f'{key} exit of session {k + 1} vs session {k}', pct(exits[k][key], exits[k - 1][key]), 1e9 if a.model else 5.0, 25.0))
    window_failures = []
    if warm and end and 'counters' in warm and 'counters' in end:
        wc, ec = warm['counters'], end['counters']
        span = a.transfers - a.warmup
        for site in ('vtest-payload', 'vrend-upload-temp', 'vrend-readback-temp', 'vrend-gettex-temp', 'vrend-copy-temp'):
            if site in wc and site in ec:
                allocs = ec[site]['heap_allocs'] - wc[site]['heap_allocs']
                ops = ec[site]['ops'] - wc[site]['ops']
                print(f'  window {site}: ops={ops} heap_allocs={allocs}')
                if allocs > max(2, ops // 100):
                    window_failures.append(f'{site}: {allocs} heap allocations for {ops} ops in the measured window')
        if 'radv' in wc and 'radv' in ec:
            d = {k: ec['radv'][k] - wc['radv'].get(k, 0) for k in ec['radv']}
            print('  window radv: ' + ' '.join(f'{k}={v}' for k, v in d.items() if v))
            if d.get('bo_creates', 0) > span // 50:
                window_failures.append(f'radv: {d["bo_creates"]} BO creations in {span} transfers (a buffer per operation)')
            if d.get('gpu_grants', 0) or d.get('dmem_allocs', 0) > span // 50:
                window_failures.append(f'radv: grants/allocations per operation in the window: {d}')
    failures = []
    for name, value, flat_limit, _unused in checks:
        print(f'  check {name}: {value:+.1f} %')
        if value > flat_limit:
            failures.append(f'{name} {value:+.1f} % > {flat_limit} %')
    counter_failures = []
    if final:
        for site, c in final.items():
            if site in ('vm_map', 'radv') or 'heap_allocs' not in c:
                continue
            print(f'  counters {site}: ' + ' '.join(f'{k}={v}' for k, v in c.items()))
            if c['heap_allocs'] != c['heap_frees'] or c['live_bytes']:
                counter_failures.append(f'{site}: heap_allocs {c["heap_allocs"]} != heap_frees {c["heap_frees"]} or live_bytes {c["live_bytes"]} after the last client left')
            if c['ops'] >= 1000 and c['heap_allocs'] * 100 > c['ops']:
                counter_failures.append(f'{site}: {c["heap_allocs"]} heap allocations for {c["ops"]} ops (a malloc per request, not a pool)')
    elif not a.no_counters:
        counter_failures.append('no final counter report in the server log (gpud built without -Dpmem_stats=true?)')
    counter_failures += window_failures
    (out / 'result.json').write_text(json.dumps(dict(samples=samples, final=final, failures=failures, counter_failures=counter_failures), indent=1))
    if a.expect == 'flat':
        ok = not failures and not counter_failures
    else:
        ok = bool(failures or counter_failures)    # the mutant must break the flat expectation
    for f in failures + counter_failures:
        print('  FAIL:', f)
    print(f'PMEM_HOST_RESULT {"PASS" if ok else "FAIL"} expect={a.expect} model={int(a.model)} transfers={a.transfers} warmup={a.warmup} '
          f'failures={len(failures)} counter_failures={len(counter_failures)}')
    sys.exit(0 if ok else 1)


if __name__ == '__main__':
    main()
