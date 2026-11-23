#!/usr/bin/env python3
"""Run a deqp-vk case list on the guest's Venus device, standalone (python3 standard library only; no guest configuration).

  ./run-cts.py [--caselist FILE] [--batch N] [--silence SECONDS] [--out DIR]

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
    ap.add_argument('--caselist', default=os.path.join(HERE, 'sparse-console.txt'))
    ap.add_argument('--batch', type=int, default=40)
    ap.add_argument('--silence', type=int, default=180)
    ap.add_argument('--device-id', type=int, help='1-based Vulkan device index (default: the Venus device found with vulkaninfo)')
    ap.add_argument('--out', default=os.path.expanduser('~/cts-out'))
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    dev, name = (a.device_id, 'given') if a.device_id else venus_device_id()
    print(f'device id {dev}: {name}', flush=True)
    todo = [l.strip() for l in open(a.caselist) if l.strip() and not l.startswith('#')]
    results, n = collections.OrderedDict(), 0
    t0 = time.time()
    while todo:
        batch, todo = todo[:a.batch], todo[a.batch:]
        while batch:
            n += 1
            cl, qpa = os.path.join(a.out, f'b{n}.txt'), os.path.join(a.out, f'b{n}.qpa')
            open(cl, 'w').write('\n'.join(batch) + '\n')
            if os.path.exists(qpa):
                os.unlink(qpa)
            log = open(os.path.join(a.out, f'b{n}.out'), 'wb')
            proc = subprocess.Popen([os.path.join(HERE, 'deqp-vk'), f'--deqp-caselist-file={cl}', f'--deqp-log-filename={qpa}',
                                     '--deqp-log-images=disable', '--deqp-log-shader-sources=disable', '--deqp-watchdog=disable',
                                     '--deqp-crashhandler=enable', f'--deqp-vk-device-id={dev}'],
                                    cwd=HERE, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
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
            print(f'[{len(results)}] batch {n}: {len(done)} done, {time.time() - t0:.0f}s', flush=True)
    with open(os.path.join(a.out, 'results.tsv'), 'w') as f:
        for c, (st, d) in results.items():
            f.write(f'{c}\t{st}\t{d}\n')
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
