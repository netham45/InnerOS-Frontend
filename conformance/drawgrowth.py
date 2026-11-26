#!/usr/bin/env python3
"""Draw-growth host check: what does the real gpud (vtest -> vrend -> Zink -> RADV PS5 winsys host model) allocate and free per GL DRAW, and
on which threads?

  env/run python3 conformance/drawgrowth.py --gpud build/pmem/b-NAME/gpud-host-inplace [--mode hl|wr|var|keep|cycle] [--frames 400] [--draws 600]
                                            [--tc on|off] [--xmodel] [--expect flat|growth|report] [--max-live-per-draw BYTES] [--out DIR]
  (keep with --draws 1: one linked program per draw, so --max-live-per-draw is the live heap per program the server may keep)

Why (console, R45 Firefox anim.html and the user's sessions on the R45b installer, 9530 logs): the compositor's anonymous map grew by ~200 bytes
per GL draw (Half-Life in game: ~1 new <=256 KiB region per 600-draw SUBMIT_CMD2) and never gave it back, while Half-Life's menu and GTA III
(21 M draws in one session) did not grow; the stall regime started when the compositor's anonymous + GPU direct memory reached ~2.6-2.9 GB.
The canvas-style load of conformance/pmem.py (identical draws) does not show it: these loads upload per draw (tools/drawstorm.c).

What runs: gpud-host-inplace with client tools/drawstorm.c over Mesa virgl (vtest, in-place guest RAM split into 16 KiB runs), under either
  - the allocation census preload (default; tools/pmem_census_preload.c over common/census): live heap bytes by call site AND heap blocks freed
    by another thread than the one that allocated them (xfree, by site), or
  - --xmodel: tools/pmem_xthread_model.c, an allocator MODEL in which a block freed by another thread is never reused (the free is swallowed).
    An assumption about the console's libc, not a measurement of it: it shows what the cross-thread churn turns into if the console allocator
    parks such frees.  Measured: RSS and /proc maps.
--tc off sets GALLIUM_THREAD=0 in the server (what the compositor does since this change, compositor/src/ps5wl.c); --tc on forces the gallium
threaded context (the R45b behaviour).  Samples at: client ready, after the warm-up (first quarter of the frames), after the last frame, after
the client exited.  The window is warm-up -> last frame.

Verdict (window): census runs: live bytes per draw and cross-thread freed bytes per draw; --xmodel runs: RSS growth per draw.
  --expect flat:   census live < 4 B/draw and xfree < 8 B/draw;   xmodel RSS < 8 B/draw
  --expect growth: census live >= 32 B/draw or xfree >= 32 B/draw; xmodel RSS >= 32 B/draw   (the mutant / old-behaviour check)
Prints DRAWGROWTH_RESULT PASS|FAIL; exit 0 when the expectation holds (--expect report: always 0)."""
import argparse, json, os, shutil, signal, subprocess, sys, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'conformance'))
import pmem  # noqa: E402  (helpers: compile_helpers, sample, census_last, need)

B = ROOT / 'build'
WORK = B / 'pmem'
TOOLS = ROOT / 'conformance/tools'


def build_helpers():
    virgl = pmem.need(B / 'conformance/mesa-virgl/sysroot/lib', 'conformance Mesa virgl sysroot')
    inc = pmem.need(B / 'conformance/mesa-src/include', 'Mesa headers of the conformance build')
    jobs = [(WORK / 'drawstorm', TOOLS / 'drawstorm.c',
             ['gcc', '-O1', f'-I{inc}', '-o', str(WORK / 'drawstorm'), str(TOOLS / 'drawstorm.c'), f'-L{virgl}', f'-Wl,-rpath-link,{virgl}',
              '-Wl,--allow-shlib-undefined', '-lEGL', '-lGL', '-lm']),
            (WORK / 'pmem_xthread_model.so', TOOLS / 'pmem_xthread_model.c',
             ['gcc', '-shared', '-fPIC', '-O1', '-o', str(WORK / 'pmem_xthread_model.so'), str(TOOLS / 'pmem_xthread_model.c'), '-ldl', '-lpthread'])]
    for out, src, cmd in jobs:
        if not out.exists() or out.stat().st_mtime < src.stat().st_mtime:
            subprocess.run(cmd, check=True)


def report_lines(path, kinds=('top-growth', 'top-xfree'), n=6):
    """The newest census report's site lines of the given kinds (at most n each)."""
    text = Path(path).read_text(errors='replace').split('\n')
    starts = [i for i, l in enumerate(text) if l.startswith('census: totals')]
    if not starts:
        return []
    block = text[starts[-1]:]
    return [l for k in kinds for l in [x for x in block if x.startswith(f'census: {k} ')][:n]]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--gpud', required=True)
    ap.add_argument('--mode', default='hl', choices=['hl', 'wr', 'var', 'keep', 'cycle'])
    ap.add_argument('--frames', type=int, default=400)
    ap.add_argument('--draws', type=int, default=600)
    ap.add_argument('--tc', choices=['on', 'off', 'default'], default='default', help='gallium threaded context in the server (GALLIUM_THREAD)')
    ap.add_argument('--xmodel', action='store_true', help='run the server under the cross-thread retaining allocator model instead of the census')
    ap.add_argument('--expect', choices=['flat', 'growth', 'report'], default='report')
    ap.add_argument('--max-live-per-draw', type=float, metavar='BYTES',
                    help='census runs: also require window live growth <= BYTES per draw (keep mode with --draws 1: per linked program)')
    ap.add_argument('--radv-lib', help='libvulkan_radeon.so of a private host-model build')
    ap.add_argument('--out', default=str(WORK / 'drawgrowth'))
    ap.add_argument('--server-env', action='append', default=[], metavar='K=V', help='extra environment of the server (repeatable)')
    a = ap.parse_args()
    if os.environ.get('PS5WL_BUILD_ENV') != '1':
        sys.exit('drawgrowth.py: run through env/run')
    import run
    gpud = pmem.need(a.gpud, 'gpud-host-inplace').resolve()
    icd = pmem.need(B / 'mesa/host-model/sysroot/share/vulkan/icd.d/radeon_icd.x86_64.json', 'RADV host model')
    if a.radv_lib:
        icd = WORK / 'radeon_icd_drawgrowth.json'
        icd.write_text(json.dumps({'ICD': {'api_version': '1.4.354', 'library_arch': '64', 'library_path': str(Path(a.radv_lib).resolve())},
                                   'file_format_version': '1.0.1'}))
    radv = pmem.need(a.radv_lib or B / 'mesa/host-model/sysroot/lib/libvulkan_radeon.so', 'RADV host model library')
    zinklib = pmem.need(B / 'mesa/host-zink/sysroot/lib', 'host Zink')
    pmem.compile_helpers()
    build_helpers()
    out = Path(a.out)
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    run.GPUD_INPLACE = gpud
    run.LVP_ICD = icd
    orig_server_env, orig_client_env = run.server_env, run.client_env

    def server_env(base):
        e = orig_server_env(base)
        e.pop('LIBGL_ALWAYS_SOFTWARE', None)
        parts = e['LD_LIBRARY_PATH'].split(':')
        e['LD_LIBRARY_PATH'] = ':'.join([parts[0], str(zinklib)] + [x for x in parts[1:] if 'mesa-zink' not in x])
        first = str(WORK / ('pmem_xthread_model.so' if a.xmodel else 'pmem_census_preload.so'))
        e['LD_PRELOAD'] = ':'.join([first, str(WORK / 'pmem_host_shim.so'), str(radv)])
        e['PMEM_CENSUS_OUT'] = str(out / 'census.log')
        e['PMEM_CENSUS_TOP'] = '16'
        e['PMEM_XMODEL_OUT'] = str(out / 'xmodel.log')
        e['GPUD_PMEM_INTERVAL_MS'] = '2000'
        if a.tc != 'default':
            e['GALLIUM_THREAD'] = '1' if a.tc == 'on' else '0'
        e.update(kv.split('=', 1) for kv in a.server_env)
        return e

    def client_env(mode, server):
        e = orig_client_env(mode, server)
        e['LD_PRELOAD'] = str(WORK / 'pmem_split_runs.so')
        e['PMEM_RUN_KIB'] = '16'
        return e

    run.server_env, run.client_env = server_env, client_env
    log = open(out / 'gpud.log', 'ab')
    server = run.Server(out, log, True, True)
    server.start()
    pid = server.proc.pid
    samples = []

    def take(tag):
        time.sleep(1.0)
        d = pmem.sample(pid)
        if a.xmodel:
            report = out / 'xmodel.log'
            n_before = report.read_text().count('xmodel:') if report.exists() else 0
            os.kill(pid, signal.SIGUSR2)
            for _ in range(50):
                time.sleep(0.1)
                if report.exists() and report.read_text().count('xmodel:') > n_before:
                    break
            last = report.read_text().strip().split('\n')[-1] if report.exists() else ''
            d['xmodel'] = {k: int(v) for k, v in (kv.split('=') for kv in last.split()[1:])} if last.startswith('xmodel:') else {}
        else:
            report = out / 'census.log'
            n_before = report.read_text(errors='replace').count('census: totals') if report.exists() else 0
            os.kill(pid, signal.SIGUSR1)
            for _ in range(150):
                time.sleep(0.1)
                if report.exists() and report.read_text(errors='replace').count('census: totals') > n_before:
                    break
            time.sleep(0.3)
            d['census'] = pmem.census_last(report)
            for line in reversed(report.read_text(errors='replace').split('\n')):
                if line.startswith('census: totals'):
                    d['census'].update({k: int(v) for k, v in (kv.split('=') for kv in line.split() if kv.startswith('xfree_'))})
                    break
        d['tag'] = tag
        d['t'] = round(time.time(), 3)
        samples.append(d)
        print(json.dumps({k: v for k, v in d.items() if k != 'census'} |
                         ({'live': d['census'].get('heap_live_bytes'), 'xfree': d['census'].get('xfree_bytes')} if 'census' in d else {})), flush=True)
        return d

    steps = {}
    try:
        env = run.client_env('gles-gpud', server)
        p = subprocess.Popen([str(WORK / 'drawstorm'), a.mode, str(a.frames), str(a.draws), 'p'], env=env, stdin=subprocess.PIPE,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        for want in ('ready', 'marked', 'loaded'):
            line = p.stdout.readline()
            if want not in line:
                sys.exit(f'drawgrowth.py: client said {line!r} instead of {want}: {p.stderr.read()[-600:]}')
            steps[want] = take(want)
            p.stdin.write('go\n')
            p.stdin.flush()
        p.communicate(timeout=900)
        steps['exited'] = take('exited')
    finally:
        server.stop()
    draws = (a.frames - a.frames // 4) * a.draws
    w, e = steps['marked'], steps['loaded']
    secs = e['t'] - w['t']
    result = dict(mode=a.mode, tc=a.tc, xmodel=a.xmodel, frames=a.frames, draws_per_frame=a.draws, window_draws=draws, window_s=secs, samples=samples)
    rss_bpd = (e['rss_kib'] - w['rss_kib']) * 1024 / draws
    print(f'  window: {draws} draws in {secs:.2f} s, regions {e["regions"] - w["regions"]:+d}, rss {(e["rss_kib"] - w["rss_kib"]) / 1024:+.1f} MiB '
          f'({rss_bpd:.1f} B/draw)')
    if a.xmodel:
        kept = (e['xmodel'].get('retained_bytes', 0) - w['xmodel'].get('retained_bytes', 0)) / draws
        anon = (e['rss_anon_kib'] - w['rss_anon_kib']) * 1024 / draws
        result.update(retained_bytes_per_draw=kept, rss_anon_bytes_per_draw=anon)
        print(f'  xmodel: retained {kept:.1f} B/draw ({(e["xmodel"].get("retained_n", 0) - w["xmodel"].get("retained_n", 0)) / draws:.3f} blocks/draw), '
              f'RssAnon {anon:+.1f} B/draw')
        flat, growth = kept < 8, kept >= 32
    else:
        live_bpd = (e['census']['heap_live_bytes'] - w['census']['heap_live_bytes']) / draws
        xfree_bpd = (e['census'].get('xfree_bytes', 0) - w['census'].get('xfree_bytes', 0)) / draws
        xfree_n = (e['census'].get('xfree_n', 0) - w['census'].get('xfree_n', 0)) / draws
        alloc_bpd = (e['census']['heap_alloc_bytes'] - w['census']['heap_alloc_bytes']) / draws
        result.update(live_bytes_per_draw=live_bpd, xfree_bytes_per_draw=xfree_bpd, xfree_per_draw=xfree_n, alloc_bytes_per_draw=alloc_bpd)
        print(f'  census: live {live_bpd:+.2f} B/draw, allocated {alloc_bpd:.0f} B/draw, cross-thread freed {xfree_bpd:.1f} B/draw '
              f'({xfree_n:.3f} frees/draw)')
        for line in report_lines(out / 'census.log'):
            print('   ', line[:240])
        flat, growth = live_bpd < 4 and xfree_bpd < 8, live_bpd >= 32 or xfree_bpd >= 32
    (out / 'result.json').write_text(json.dumps(result, indent=1))
    ok = {'flat': flat, 'growth': growth, 'report': True}[a.expect]
    if a.max_live_per_draw is not None and not a.xmodel:
        ok = ok and live_bpd <= a.max_live_per_draw
        print(f'  live ceiling {a.max_live_per_draw:.0f} B/draw: {"held" if live_bpd <= a.max_live_per_draw else "EXCEEDED"}')
    print(f'DRAWGROWTH_RESULT {"PASS" if ok else "FAIL"} expect={a.expect} mode={a.mode} tc={a.tc} xmodel={int(a.xmodel)} draws={draws}')
    sys.exit(0 if ok else 1)


if __name__ == '__main__':
    main()
