#!/usr/bin/env python3
"""Host test for deps/mesa/patches/0026 (ps5wl_radv_gpu_retire_state of the RADV PS5 winsys: 0 retired / 1 in flight / -1 lost, sticky).

Drives the HOST-MODEL RADV with radv-retire-state.c (the marker is wound back by the harness to make a submission "not run", see the C file;
the stall is the winsys's real 10 s timeout), then rebuilds the driver with one defect at a time (mutants) and requires each to fail. The lock
discipline of the function (registry lock held around the marker read, no submit lock) is checked on the source text as well, since a missing
lock cannot be seen from a single reader.

Needs the private host-model build of the PATCHED tree (0025 + 0026, and the host-model export hunks 0025b / the retire-state line in
src/vulkan/vulkan.sym applied to that private tree only):
    env/run build/pmem/mk-host-model.sh
usage (inside the build container; ~1 minute per run, the stall takes 10 s):
    env/run python3 deps/mesa/tests/radv-retire-state.py [--src build/pmem/mesa-src] [--build build/pmem/mesa-host-model] [--no-mutants]
"""
import argparse, os, re, shutil, subprocess, sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
PATCH25 = ROOT / 'deps/mesa/patches/0025-ps5-radv-memory-counters-and-pool-grant.patch'
WINSYS = 'src/amd/vulkan/winsys/ps5/radv_ps5_winsys.c'


def sh(cmd, **kw):
    return subprocess.run(cmd, text=True, capture_output=True, **kw)


def replace_once(old, new):
    def f(text):
        if text.count(old) != 1:
            sys.exit('mutant pattern not found exactly once: %r' % old)
        return text.replace(old, new, 1)
    return f


def poll_reads_submitted_first(text):
    line = '   const uint64_t submitted = p_atomic_read(&queue->submitted_seq);\n'
    head = 'radv_ps5_queue_poll(struct radv_ps5_queue *queue)\n{\n'
    if text.count(line) != 1 or text.count(head) != 1:
        sys.exit('poll pattern not found')
    return text.replace(line, '', 1).replace(head, head + line, 1)


MUTANTS = [
    ('LOST is not sticky (cleared by a read)', replace_once(
        '   return __atomic_load_n(&radv_ps5_gpu_lost, __ATOMIC_RELAXED) ? -1 : state;\n',
        '   return __atomic_exchange_n(&radv_ps5_gpu_lost, 0, __ATOMIC_RELAXED) ? -1 : state;\n')),
    ('the stall timeout does not set LOST', replace_once('         __atomic_store_n(&radv_ps5_gpu_lost, 1, __ATOMIC_RELAXED);\n', '')),
    ('in flight reported as retired (1 -> 0)', replace_once('         state = 1;\n', '         state = 0;\n')),
    ('the queue is not registered', replace_once('   radv_ps5_queue_register(queue);\n', '')),
    ('registry read without the lock', replace_once(
        '   simple_mtx_lock(&radv_ps5_queues_lock);\n   for (unsigned i = 0; i < RADV_PS5_MAX_QUEUES; i++) {\n      struct radv_ps5_queue *const queue',
        '   for (unsigned i = 0; i < RADV_PS5_MAX_QUEUES; i++) {\n      struct radv_ps5_queue *const queue')),
    ('poll reads submitted_seq before the marker (completed_seq can jump to ~2^64)', poll_reads_submitted_first),
]


def lock_discipline(text):
    """None when the function holds the registry lock around the marker read and never takes the submit lock, else why not."""
    m = re.search(r'\nint\nps5wl_radv_gpu_retire_state\(void\)\n\{(.*?)\n\}\n', text, re.S)
    if not m:
        return 'ps5wl_radv_gpu_retire_state not found'
    body = m.group(1)
    lock = body.find('simple_mtx_lock(&radv_ps5_queues_lock)')
    poll = body.find('radv_ps5_queue_poll(')
    unlock = body.find('simple_mtx_unlock(&radv_ps5_queues_lock)')
    if not (0 <= lock < poll < unlock):
        return 'the marker is read outside the registry lock (lock@%d poll@%d unlock@%d)' % (lock, poll, unlock)
    if 'submit_lock' in body or 'wait_seq' in body or 'os_time' in body or 'sleep' in body:
        return 'the function takes the submit lock or waits'
    return None


def run_driver(drv, icd, tmp):
    env = dict(os.environ, LD_PRELOAD=str(tmp / 'budget.so'))
    r = subprocess.run([str(drv), str(icd)], text=True, capture_output=True, env=env)
    return r.returncode, r.stdout, r.stderr


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--src', default=str(ROOT / 'build/pmem/mesa-src'))
    ap.add_argument('--build', default=str(ROOT / 'build/pmem/mesa-host-model'))
    ap.add_argument('--no-mutants', action='store_true')
    args = ap.parse_args()
    src, build = Path(args.src), Path(args.build)
    icd = build / 'src/amd/vulkan/libvulkan_radeon.so'
    if os.environ.get('PS5WL_BUILD_ENV') != '1':
        sys.exit('run through env/run (the model driver needs the container libc)')
    tmp = ROOT / 'build/pmem/t'
    tmp.mkdir(parents=True, exist_ok=True)

    added = '\n'.join(l[1:] for l in PATCH25.read_text().splitlines() if l.startswith('+') and not l.startswith('+++'))
    (tmp / 'ps5wl_radv_pmem.inc').write_text('#include <stdint.h>\n' + re.search(r'struct ps5wl_radv_pmem \{.*?\n\};', added, re.S).group(0) + '\n')
    for cmd in (['gcc', '-O1', '-Wall', '-I', str(tmp), '-I', str(src / 'include'), str(HERE / 'radv-retire-state.c'), '-o', str(tmp / 'rdrv'), '-ldl', '-lpthread'],
                ['gcc', '-shared', '-fPIC', str(HERE / 'radv-pmem-granted.c'), '-o', str(tmp / 'budget.so')]):
        r = sh(cmd)
        if r.returncode:
            sys.exit('FAIL: ' + ' '.join(cmd) + '\n' + r.stderr)

    why = lock_discipline((src / WINSYS).read_text())
    print('source: lock discipline %s' % ('ok' if not why else 'FAIL: ' + why))
    if why:
        sys.exit(1)
    if not icd.exists():
        sys.exit('FAIL: %s does not exist (env/run build/pmem/mk-host-model.sh)' % icd)
    rc, out, err = run_driver(tmp / 'rdrv', icd, tmp)
    print(out.rstrip())
    print('stderr: ' + ' | '.join(l for l in err.splitlines() if 'radv/ps5' in l))
    print('patched  rc=%d' % rc)
    if rc:
        sys.exit('FAIL: the patched driver does not pass')
    if args.no_mutants:
        return

    survivors = []
    path = src / WINSYS
    original = path.read_text()
    try:
        for name, mutate in MUTANTS:
            path.write_text(mutate(original))
            why = lock_discipline(path.read_text())
            if why:   # a defect the source check owns: nothing to run (an unbalanced unlock would be undefined)
                path.write_text(original)
                print('mutant   %-72s killed: source check: %s' % (name, why))
                continue
            try:
                r = sh(['ninja', '-C', str(build), 'src/amd/vulkan/libvulkan_radeon.so'])
                if r.returncode:
                    sys.exit('mutant does not build: %s\n%s' % (name, r.stdout[-2000:]))
                mutant_icd = tmp / 'mutant-libvulkan_radeon.so'
                shutil.copyfile(icd, mutant_icd)
            finally:
                path.write_text(original)
            rc, out, err = run_driver(tmp / 'rdrv', mutant_icd, tmp)
            fails = [l.strip() for l in out.splitlines() if l.strip().startswith('FAIL')]
            how = ('source check: ' + why) if why else (fails[0] if fails else 'rc=%d %s' % (rc, out.strip().splitlines()[-1] if out.strip() else ''))
            killed = bool(why) or rc != 0
            print('mutant   %-72s %s' % (name, ('killed: ' + how) if killed else 'SURVIVED'))
            if not killed:
                survivors.append(name)
    finally:
        path.write_text(original)
        sh(['ninja', '-C', str(build), 'src/amd/vulkan/libvulkan_radeon.so'])
    if survivors:
        sys.exit('FAIL: mutants survived: ' + ', '.join(survivors))
    print('radv retire state: patched passes, %d mutants killed' % len(MUTANTS))


main()
