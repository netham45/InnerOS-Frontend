#!/usr/bin/env python3
"""Run piglit tests in the guest (python3 standard library only).  Each test is its own process; its last 'PIGLIT: {...}' line is the verdict; no verdict = Crash,
no exit within --timeout = Timeout.  The bundle is the cwd (bin/, lib/, tests/, lists/); the platform is waffle's surfaceless EGL (the guest's render node, no X).

  ./run-piglit.py --list lists/piglit-fbo.tsv [--filter REGEX] [--sample K] [--time-limit S] [--timeout S] [--jobs N] [--out DIR]
results: DIR/results.tsv (name, status, detail), DIR/summary.txt (counts per group = first two '@' parts of the name).  Same --out again = resume."""
import argparse, collections, concurrent.futures, json, os, re, shlex, signal, subprocess, sys, threading, time
HERE = os.path.dirname(os.path.abspath(__file__))
MAP = {'pass': 'Pass', 'warn': 'QualityWarning', 'skip': 'NotSupported', 'fail': 'Fail', 'crash': 'Crash', 'timeout': 'Timeout'}


def run_one(cmd, timeout):
    env = dict(os.environ, PIGLIT_PLATFORM='surfaceless_egl', PIGLIT_SOURCE_DIR=HERE,
               LD_LIBRARY_PATH=os.path.join(HERE, 'lib') + (':' + os.environ['LD_LIBRARY_PATH'] if os.environ.get('LD_LIBRARY_PATH') else ''))
    env.setdefault('EGL_PLATFORM', 'surfaceless')
    try:
        p = subprocess.Popen(shlex.split(cmd), cwd=HERE, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True)
    except FileNotFoundError:
        return 'NotSupported', 'test binary not built for this platform'
    try:
        out, _ = p.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        os.killpg(p.pid, signal.SIGKILL)
        p.communicate()
        return 'Timeout', 'no exit in %ds' % timeout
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
        return 'Crash', ('exit %d: ' % p.returncode + ' '.join(text.strip().split('\n')[-2:]))[:200]
    detail = ' '.join(l for l in text.split('\n') if l and not l.startswith('PIGLIT:'))[-200:]
    return MAP.get(verdict.get('result', 'crash'), 'Fail'), detail


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--list', required=True)
    ap.add_argument('--filter')
    ap.add_argument('--sample', type=int, default=1)
    ap.add_argument('--time-limit', type=int, default=0)
    ap.add_argument('--timeout', type=int, default=60)
    ap.add_argument('--jobs', type=int, default=1)
    ap.add_argument('--out', default=os.path.expanduser('~/piglit-out'))
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    rows = [l.rstrip('\n').split('\t', 1) for l in open(a.list if os.path.isabs(a.list) else os.path.join(HERE, a.list)) if '\t' in l]
    if a.filter:
        rx = re.compile(a.filter)
        rows = [r for r in rows if rx.search(r[0])]
    if a.sample > 1:
        rows = rows[::a.sample]
    results, tsv = collections.OrderedDict(), os.path.join(a.out, 'results.tsv')
    if os.path.exists(tsv):
        for line in open(tsv):
            n, st, d = (line.rstrip('\n').split('\t') + ['', ''])[:3]
            if n:
                results[n] = (st, d)
    total = len(rows)
    todo = [r for r in rows if r[0] not in results]
    print(f'{total} tests selected, {total - len(todo)} already done, {len(todo)} to run', flush=True)
    lock, t0, stop = threading.Lock(), time.time(), [False]

    def save():
        with open(tsv, 'w') as f:
            for n, (st, d) in results.items():
                f.write(f'{n}\t{st}\t{d.replace(chr(9), " ").replace(chr(10), " ")}\n')

    def work(r):
        if stop[0]:
            return
        if a.time_limit and time.time() - t0 > a.time_limit:
            stop[0] = True
            return
        res = run_one(r[1], a.timeout)
        with lock:
            results[r[0]] = res
            if len(results) % 50 == 0:
                save()
                print(f'[{len(results)}/{total}] {time.time() - t0:.0f}s', flush=True)
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        list(ex.map(work, todo))
    save()
    if stop[0]:
        print(f'time limit {a.time_limit}s reached, {total - len(results)} tests left (run again with the same --out to continue)', flush=True)
    counts = collections.Counter(st for st, _ in results.values())
    with open(os.path.join(a.out, 'summary.txt'), 'w') as f:
        f.write(' '.join(f'{k}={v}' for k, v in sorted(counts.items())) + '\n')
        by = collections.defaultdict(collections.Counter)
        for n, (st, _) in results.items():
            by['@'.join(n.split('@')[:2])][st] += 1
        for g, cnt in sorted(by.items()):
            f.write(f'{g}\t' + ' '.join(f'{k}={v}' for k, v in sorted(cnt.items())) + '\n')
    print(open(os.path.join(a.out, 'summary.txt')).read())


if __name__ == '__main__':
    main()
