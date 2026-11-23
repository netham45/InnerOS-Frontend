#!/usr/bin/env python3
"""Run piglit tests through gpud vs directly (same harness shape as run.py; compare.py compares the results).

  conformance/piglit_list.sh PROFILE [REGEX] > list.tsv     (host python; name<TAB>command, cwd = build/conformance/piglit-build)
  ./env/run python3 conformance/piglit_run.py MODE list.tsv --out DIR [--filter REGEX] [--jobs N] [--timeout S]

MODE gl-direct: Mesa Zink over lavapipe, no gpud;  gl-gpud: Mesa virgl (vtest, gpud dialect) -> gpud-host -> vrend -> Zink -> lavapipe.
A test runs in its own process; its last 'PIGLIT: {...}' line is the verdict (pass/fail/skip/warn); no verdict = Crash/Timeout."""
import argparse, concurrent.futures, json, os, re, shlex, signal, subprocess, sys, threading, time
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import run  # noqa: E402

ROOT = run.ROOT
PIGLIT = run.C / 'piglit-build'
WAFFLE_LIB = run.C / 'waffle-sysroot/lib/x86_64-linux-gnu'
MAP = {'pass': 'Pass', 'warn': 'QualityWarning', 'skip': 'NotSupported', 'fail': 'Fail', 'crash': 'Crash', 'timeout': 'Timeout'}


def env_for(mode, server):
    env = run.client_env('gles-direct' if mode == 'gl-direct' else 'gles-gpud', server)
    env['LD_LIBRARY_PATH'] = str(WAFFLE_LIB) + ':' + env['LD_LIBRARY_PATH'] + ':' + str(run.C / 'hostlibs')
    env['PIGLIT_PLATFORM'] = 'surfaceless_egl'
    env['PIGLIT_SOURCE_DIR'] = str(run.C / 'piglit')
    return env


def run_one(cmd, env, timeout):
    t0 = time.monotonic()
    try:
        p = subprocess.Popen(shlex.split(cmd), cwd=PIGLIT, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, start_new_session=True)
    except FileNotFoundError:        # a test binary this build does not have (GLX tests, no X in the harness): not a result
        return 'skip', 'binary not built', time.monotonic() - t0
    try:
        out, _ = p.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        os.killpg(p.pid, signal.SIGKILL)
        out, _ = p.communicate()
        return 'timeout', 'timeout', time.monotonic() - t0
    text = out.decode(errors='replace')
    verdict = None
    for line in text.split('\n'):
        if line.startswith('PIGLIT:'):
            try:
                verdict = json.loads(line[7:].strip().replace("'", '"'))
            except ValueError:
                m = re.search(r'"result":\s*"(\w+)"', line)
                verdict = {'result': m.group(1)} if m else None
    if verdict is None:
        tail = ' '.join(text.strip().split('\n')[-2:])[:200]
        return 'crash', f'exit {p.returncode}: {tail}', time.monotonic() - t0
    detail = ' '.join(l for l in text.split('\n') if l and not l.startswith('PIGLIT:'))[-200:]
    return verdict.get('result', 'crash'), detail, time.monotonic() - t0


def worker(args, wid, queue, lock, results):
    wdir = Path(args.out) / f'w{wid}'
    wdir.mkdir(parents=True, exist_ok=True)
    server = run.Server(wdir, open(wdir / 'gpud.log', 'ab'), args.inplace) if args.mode == 'gl-gpud' else None
    while True:
        with lock:
            if not queue:
                break
            name, cmd = queue.pop(0)
        if server and not server.alive():
            server.start()
        res, detail, secs = run_one(cmd, env_for(args.mode, server), args.timeout)
        with lock:
            results[name] = (MAP.get(res, 'Fail'), detail.replace('\t', ' ').replace('\n', ' '))
            if len(results) % 200 == 0:
                print(f'[{len(results)}]', flush=True)
    if server:
        server.stop()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('mode', choices=['gl-direct', 'gl-gpud'])
    ap.add_argument('list')
    ap.add_argument('--out', required=True)
    ap.add_argument('--filter', default='')
    ap.add_argument('--jobs', type=int, default=8)
    ap.add_argument('--timeout', type=int, default=60)
    ap.add_argument('--limit', type=int, default=0)
    ap.add_argument('--inplace', action='store_true', help='gl-gpud on the console route (gpud-host-inplace, ATTACH_RUNS backing, TRANSFER3D)')
    args = ap.parse_args()
    args.out = str(Path(args.out).resolve())
    tests = [l.rstrip('\n').split('\t', 1) for l in Path(args.list).read_text().split('\n') if l]
    if args.filter:
        rx = re.compile(args.filter)
        tests = [t for t in tests if rx.search(t[0])]
    if args.limit:
        tests = tests[:args.limit]
    Path(args.out).mkdir(parents=True, exist_ok=True)
    print(f'{args.mode}: {len(tests)} tests, {args.jobs} jobs', flush=True)
    queue, lock, results = list(tests), threading.Lock(), {}
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as ex:
        for f in [ex.submit(worker, args, i, queue, lock, results) for i in range(args.jobs)]:
            f.result()
    counts = {}
    with open(Path(args.out) / 'results.tsv', 'w') as f:
        for name, _ in tests:
            s, d = results.get(name, ('NotRun', ''))
            counts[s] = counts.get(s, 0) + 1
            f.write(f'{name}\t{s}\t{d}\n')
    text = ' '.join(f'{k}={v}' for k, v in sorted(counts.items()))
    (Path(args.out) / 'summary.txt').write_text(text + '\n')
    print(text)


if __name__ == '__main__':
    main()
