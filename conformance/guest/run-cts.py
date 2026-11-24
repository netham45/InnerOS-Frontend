#!/usr/bin/env python3
"""Run a dEQP case list in the guest (deqp-vk on the Venus device, deqp-gles2/3/31 on the guest's stock Mesa EGL), standalone
(python3 standard library only; no guest configuration).

  ./run-cts.py [--suite vk|gles2|gles3|gles31] [--caselist FILE] [--filter REGEX] [--sample K] [--time-limit SECONDS]
               [--batch N] [--silence SECONDS] [--out DIR]
  --suite     vk (default) | gles2 | gles3 | gles31; the default case list is lists/<suite>.txt (the CTS mustpass list)
  --filter    only cases matching the regex; --sample K: every K-th case of the (filtered) list, evenly spread; --time-limit: stop starting
              new batches after that many seconds (results so far are kept; run again with the same --out to resume: cases already in
              results.tsv are skipped).  results.tsv is rewritten after every batch.

Run from the directory holding deqp-vk and its vulkan/ data directory (the package built by conformance/guest/pack.sh, copied to
/home/ubuntu).  The device is the one `vulkaninfo --summary` lists as Virtio-GPU Venus.  A case that crashes or stays silent for
--silence seconds is recorded (Crash / Timeout) and the run resumes after it.  Writes DIR/results.tsv (case, status, detail) and DIR/summary.txt.
"""
import argparse, collections, os, re, signal, subprocess, sys, time
HERE = os.path.dirname(os.path.abspath(__file__))
BEGIN = re.compile(r'^#beginTestCaseResult (\S+)')
RESULT = re.compile(r'<Result StatusCode="([^"]+)">(.*?)</Result>|<Result StatusCode="([^"]+)"\s*/>')

def venus_device_id():
    out = subprocess.run(['vulkaninfo', '--summary'], capture_output=True, text=True).stdout
    gpus = re.findall(r'GPU(\d+):\n(?:.*\n)*?\s*deviceName\s*=\s*(.*)', out)
    for idx, name in gpus:
        if 'Venus' in name:
            return int(idx) + 1, name.strip()
    sys.exit('no Virtio-GPU Venus device in `vulkaninfo --summary`:\n' + out)

def suite_cmd(suite, cl, qpa, dev, window=False):
    if suite == 'vk':
        return ['./deqp-vk', f'--deqp-caselist-file={cl}', f'--deqp-log-filename={qpa}', '--deqp-log-images=disable',
                '--deqp-log-shader-sources=disable', '--deqp-watchdog=disable', '--deqp-crashhandler=enable', f'--deqp-vk-device-id={dev}']
    if window:      # the X11/EGL build (deqp-<suite>-x11): a real EGL window surface on the desktop (DISPLAY), composited by KWin
        return [f'./deqp-{suite}-x11', f'--deqp-caselist-file={cl}', f'--deqp-log-filename={qpa}', '--deqp-log-images=disable',
                '--deqp-log-shader-sources=disable', '--deqp-watchdog=disable', '--deqp-crashhandler=enable', '--deqp-surface-width=256',
                '--deqp-surface-height=256', '--deqp-surface-type=window', '--deqp-visibility=windowed', '--deqp-gl-config-name=rgba8888d24s8ms0']
    return [f'./deqp-{suite}', f'--deqp-caselist-file={cl}', f'--deqp-log-filename={qpa}', '--deqp-log-images=disable',
            '--deqp-log-shader-sources=disable', '--deqp-watchdog=disable', '--deqp-crashhandler=enable', '--deqp-surface-width=256',
            '--deqp-surface-height=256', '--deqp-surface-type=fbo', '--deqp-visibility=hidden', '--deqp-gl-config-name=rgba8888d24s8ms0']

def parse(path):
    done, open_case = {}, None
    if not os.path.exists(path):
        return done, None
    for line in open(path, errors='replace'):
        m = BEGIN.match(line)
        if m:
            open_case = m.group(1)
            continue
        if open_case:
            r = RESULT.search(line)
            if r:
                done[open_case] = (r.group(1) or r.group(3), (r.group(2) or '')[:200])
        if line.startswith('#endTestCaseResult') and open_case:
            done.setdefault(open_case, ('InternalError', 'no Result element'))
            open_case = None
    return done, open_case

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--suite', default='vk', choices=('vk', 'gles2', 'gles3', 'gles31'))
    ap.add_argument('--window', action='store_true', help='gles*: the X11 build (deqp-<suite>-x11), real EGL window surfaces on DISPLAY (default :0) instead of the fbo surface')
    ap.add_argument('--caselist')
    ap.add_argument('--filter')
    ap.add_argument('--sample', type=int, default=1)
    ap.add_argument('--time-limit', type=int, default=0)
    ap.add_argument('--batch', type=int, default=40)
    ap.add_argument('--silence', type=int, default=180)
    ap.add_argument('--device-id', type=int, help='vk: 1-based Vulkan device index (default: the Venus device found with vulkaninfo)')
    ap.add_argument('--out', default=os.path.expanduser('~/cts-out'))
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    # deqp dlopen()s the unversioned libEGL.so / libGLESv2.so / libGLESv1_CM.so / libGL.so; the stock guest only has the runtime .so.N (no -dev
    # packages): link them into lib/ here and put lib/ on the loader path (nothing is installed system-wide).
    libdir = os.path.join(HERE, 'lib')
    os.makedirs(libdir, exist_ok=True)
    for dev_name, rt_name in (('libEGL.so', 'libEGL.so.1'), ('libGLESv2.so', 'libGLESv2.so.2'), ('libGLESv1_CM.so', 'libGLESv1_CM.so.1'),
                              ('libGL.so', 'libGL.so.1'), ('libdrm.so', 'libdrm.so.2')):
        link = os.path.join(libdir, dev_name)
        for d in ('/usr/lib/x86_64-linux-gnu', '/usr/lib64', '/usr/lib'):
            if os.path.exists(os.path.join(d, rt_name)) and not os.path.lexists(link):
                os.symlink(os.path.join(d, rt_name), link)
                break
    os.environ['LD_LIBRARY_PATH'] = libdir + (':' + os.environ['LD_LIBRARY_PATH'] if os.environ.get('LD_LIBRARY_PATH') else '')
    if a.suite == 'vk':
        dev, name = (a.device_id, 'given') if a.device_id else venus_device_id()
        print(f'device id {dev}: {name}', flush=True)
    else:
        dev = 0
        if a.window:
            os.environ.setdefault('DISPLAY', ':0')
            os.environ.pop('EGL_PLATFORM', None)
        else:
            os.environ.setdefault('EGL_PLATFORM', 'surfaceless')    # the guest's own render node, no X needed
    caselist = a.caselist or os.path.join(HERE, 'lists', a.suite + '.txt')
    todo = [l.strip() for l in open(caselist) if l.strip() and not l.startswith('#')]
    if a.filter:
        rx = re.compile(a.filter)
        todo = [c for c in todo if rx.search(c)]
    if a.sample > 1:
        todo = todo[::a.sample]
    results = collections.OrderedDict()
    tsv = os.path.join(a.out, 'results.tsv')
    if os.path.exists(tsv):                                   # resume: what an earlier run of this --out finished
        for line in open(tsv):
            c, st, d = (line.rstrip('\n').split('\t') + ['', ''])[:3]
            if c:
                results[c] = (st, d)
    total = len(todo)
    todo = [c for c in todo if c not in results]
    print(f'{a.suite}: {total} cases selected, {total - len(todo)} already done, {len(todo)} to run', flush=True)
    n = len([f for f in os.listdir(a.out) if re.fullmatch(r'b\d+\.txt', f)])
    t0 = time.time()
    while todo:
        if a.time_limit and time.time() - t0 > a.time_limit:
            print(f'time limit {a.time_limit}s reached, {len(todo)} cases left (run again with the same --out to continue)', flush=True)
            break
        batch, todo = todo[:a.batch], todo[a.batch:]
        while batch:
            n += 1
            cl, qpa = os.path.join(a.out, f'b{n}.txt'), os.path.join(a.out, f'b{n}.qpa')
            open(cl, 'w').write('\n'.join(batch) + '\n')
            if os.path.exists(qpa):
                os.unlink(qpa)
            log = open(os.path.join(a.out, f'b{n}.out'), 'wb')
            proc = subprocess.Popen(suite_cmd(a.suite, cl, qpa, dev, a.window), cwd=HERE, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
            last, changed, hung = -1, time.time(), False
            while proc.poll() is None:
                time.sleep(1)
                size = os.path.getsize(qpa) if os.path.exists(qpa) else 0
                if size != last:
                    last, changed = size, time.time()
                elif time.time() - changed > a.silence:
                    hung = True
                    os.killpg(proc.pid, signal.SIGKILL)
                    proc.wait()
            log.close()
            done, open_case = parse(qpa)
            if open_case and open_case not in done:
                done[open_case] = ('Timeout' if hung else 'Crash', f'exit {proc.returncode}')
            for c in batch:
                if c in done:
                    results[c] = done[c]
            batch = [c for c in batch if c not in done]
            if batch and not done:          # no progress at all: record the first case and move on
                results[batch[0]] = ('Crash', f'no result, exit {proc.returncode}')
                batch = batch[1:]
            for f in (qpa, os.path.join(a.out, f'b{n}.txt')):       # the log of a clean batch is not needed, keep crashed ones
                if not any(st in ('Crash', 'Timeout') for c, (st, _) in results.items() if c in done) and os.path.exists(f):
                    os.unlink(f)
            with open(tsv, 'w') as f:
                for c, (st, d) in results.items():
                    f.write(f'{c}\t{st}\t{d}\n')
            print(f'[{len(results)}/{total}] batch {n}: {len(done)} done, {time.time() - t0:.0f}s', flush=True)
    counts = collections.Counter(st for st, _ in results.values())
    with open(os.path.join(a.out, 'summary.txt'), 'w') as f:
        f.write(' '.join(f'{k}={v}' for k, v in sorted(counts.items())) + '\n')
        by = collections.defaultdict(collections.Counter)
        for c, (st, _) in results.items():
            by['.'.join(c.split('.')[:3])][st] += 1
        for g, cnt in sorted(by.items()):
            f.write(f'{g}\t' + ' '.join(f'{k}={v}' for k, v in sorted(cnt.items())) + '\n')
    print(open(os.path.join(a.out, 'summary.txt')).read())

if __name__ == '__main__':
    main()
