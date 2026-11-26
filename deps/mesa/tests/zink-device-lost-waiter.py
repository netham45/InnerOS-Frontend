#!/usr/bin/env python3
"""Host test for deps/mesa/patches/0027 (zink: a batch that is never submitted after DEVICE_LOST must not leave its waiters asleep for ever).

PS5 A3 (r4s4ra3-evidence/crash-analysis.md, gpu-hang-retire-research.md addendum): after "zink: DEVICE LOST!" the next submit of the same context ends its batch on
zink_end_batch's device-lost early return, so usage.unflushed stays true and nothing ever broadcasts usage.flush; the guest's glReadPixels then waits in
zink_batch_usage_unflushed_wait (mesa_cnd_wait <- batch_usage_wait <- zink_image_map) for ever, holding GPU host's virgl_lock (894874 ms, 62 waiters).

What runs: GPU host-host-inplace (fake core, guest RAM = a shared file) with the REAL zink (the sysroot under test) over lavapipe, a libvulkan.so.1 shim (devlost.c) that makes the
queue answer VK_ERROR_DEVICE_LOST after DEVLOST_AFTER submissions, and a Mesa virgl GLES client (conformance/tools/pmem_gl_load.c: uploads, draws, flushes, a readback every 8th
round).  No GPU hang, nothing on the console.

  env/run python3 deps/mesa/tests/zink-device-lost-waiter.py --GPU host build/GPU host/<dir>/GPU host-host-inplace --zink SYSROOT --expect released|blocked [--chain]

--expect released (zink WITH 0027): the client finishes within the bound although the device was lost, the server stops cleanly.
--expect blocked  (zink WITHOUT 0027, the mutant): the client does not finish within the bound and gdb shows a GPU host worker in cnd_wait <- zink_batch_usage_unflushed_wait <- batch_usage_wait <- zink_image_map (the A3 stack).
--chain  after the device loss, while the client is alive, HALT begins (model core) and the winsys reports lost (-1, the GPUD_TEST_GPU_RETIRE_FILE stand-in for
         ps5wl_radv_gpu_retire_state): the gated quiesce must log 'device lost is latched', the model HALT must stay refused and the guest windows stay mapped (never released).
Exit 0 when the expectation holds."""
import argparse, os, shutil, signal, subprocess, sys, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'conformance'))
B = ROOT / 'build'
WORK = B / 'so-zink' / 'devlost-run'


def sh(cmd, **kw):
    return subprocess.run(cmd, check=True, **kw)


def build_helpers(zink):
    WORK.mkdir(parents=True, exist_ok=True)
    virgl = B / 'conformance/mesa-virgl/sysroot/lib'
    inc = B / 'conformance/mesa-src/include'
    sh(['gcc', '-O1', f'-I{inc}', '-o', str(WORK / 'pmem_gl_load'), str(ROOT / 'conformance/tools/pmem_gl_load.c'), f'-L{virgl}',
        f'-Wl,-rpath-link,{virgl}', '-Wl,--allow-shlib-undefined', '-lEGL', '-lGLESv2'])
    shim = WORK / 'shim'
    shim.mkdir(exist_ok=True)
    sh(['cc', '-O1', '-shared', '-fPIC', '-Wl,-soname,libvulkan.so.1', f'-I{inc}', '-o', str(shim / 'libvulkan.so.1'),
        str(Path(__file__).with_name('devlost.c')), '-ldl'])
    return shim


def maps_of(pid, name):
    try:
        return sum(1 for l in Path(f'/proc/{pid}/maps').read_text().splitlines() if name in l)
    except OSError:
        return -1


def gdb_stacks(pid):
    r = subprocess.run(['gdb', '-batch', '-p', str(pid), '-ex', 'thread apply all bt 14'], capture_output=True, text=True, timeout=120)
    return r.stdout + r.stderr


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--GPU host', required=True)
    ap.add_argument('--zink', required=True, help='zink sysroot (conformance mesa-zink/sysroot layout): lib/libgallium-26.2.0.so')
    ap.add_argument('--expect', choices=['released', 'blocked'], required=True)
    ap.add_argument('--chain', action='store_true')
    ap.add_argument('--after', type=int, default=40, help='successful queue submissions before the device is lost')
    ap.add_argument('--bound', type=int, default=40, help='seconds the client may take after the device loss')
    a = ap.parse_args()
    if os.environ.get('PS5WL_BUILD_ENV') != '1':
        sys.exit('zink-device-lost-waiter.py: run through env/run (the helpers and the host libraries are built for the pinned container)')
    import run
    shim = build_helpers(a.zink)
    shutil.rmtree(WORK / 'w', ignore_errors=True)
    work = WORK / 'w'
    work.mkdir(parents=True)
    run.GPUD_INPLACE = Path(a.GPU host).resolve()
    run.ZINK = Path(a.zink).resolve()
    retire, req, result = work / 'gpu-retire', work / 'req', work / 'halt-result'
    retire.write_text('0')
    orig_server_env = run.server_env

    def server_env(base):
        e = orig_server_env(base)
        e['LD_LIBRARY_PATH'] = str(shim) + ':' + e['LD_LIBRARY_PATH']
        e.update(FAILPIPE_REAL=str(run.VKLOADER / 'libvulkan.so.1'), DEVLOST_AFTER=str(a.after),
                 GPUD_TEST_GPU_RETIRE_FILE=str(retire), GPUD_HOST_HALT_REQUEST_FILE=str(req), GPUD_HOST_FRAME_GONE_FILE=str(work / 'gone'),
                 GPUD_HOST_HALT_RESULT_FILE=str(result))
        return e
    run.server_env = server_env
    log = open(work / 'GPU host.log', 'ab')
    server = run.Server(work, log, True, True)
    server.start()
    pid = server.proc.pid
    fails = []

    def check(name, ok):
        print(('ok   ' if ok else 'FAIL ') + name, flush=True)
        if not ok:
            fails.append(name)

    def text():
        return (work / 'GPU host.log').read_text(errors='replace')

    def lost_seen():
        t = text()
        return 'zink: DEVICE LOST!' in t

    client = subprocess.Popen([str(WORK / 'pmem_gl_load'), '4000', ''], env=run.client_env('gles-GPU host', server), stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True)
    try:
        end = time.monotonic() + 120
        while time.monotonic() < end and not lost_seen() and client.poll() is None:
            time.sleep(0.2)
        check('the shim made the queue answer DEVICE_LOST and zink latched it (zink: DEVICE LOST!)', lost_seen())
        t_lost = time.monotonic()
        if a.chain:
            retire.write_text('-1')                      # the winsys's sticky 'lost' (stand-in for ps5wl_radv_gpu_retire_state)
            req.write_text('1')                          # HALT begins: the core asks GPU host to quiesce
        # does the client finish although the device is lost?
        while time.monotonic() - t_lost < a.bound and client.poll() is None:
            time.sleep(0.5)
        finished = client.poll() is not None
        if a.chain:
            time.sleep(3)
            t = text()
            check('chain: gated quiesce logged the latched device loss', 'GPU device lost is latched' in t)
            check('chain: model HALT stays refused (windows never released)', not result.exists())
            if not finished:
                check('chain: guest windows still mapped in GPU host while HALT is refused', maps_of(pid, 'guest-ram') > 0)
        if a.expect == 'released':
            check(f'the client finished within {a.bound} s of the device loss (waiter released)', finished)
            st = None
            if finished:
                st = client.returncode
                print(f'     client exit status {st}')
            server.stop()
            check('GPU host stopped (SIGTERM) within its bound', not server.alive())
        else:
            check(f'the client did NOT finish within {a.bound} s (worker asleep for ever, as on A3)', not finished)
            stacks = gdb_stacks(pid)
            (work / 'gdb-stacks.txt').write_text(stacks)
            check('gdb: a GPU host thread sits in cnd_wait <- zink_batch_usage_unflushed_wait (zink_batch.c:1215) <- batch_usage_wait <- zink_image_map',
                  'cnd_wait' in stacks and 'zink_batch_usage_unflushed_wait' in stacks and 'zink_batch.c:1215' in stacks and 'zink_image_map' in stacks)
    finally:
        if client.poll() is None:
            client.kill()
        client.communicate()
        server.stop()
    print(f'ZINK_DEVLOST_RESULT {"FAIL" if fails else "PASS"} expect={a.expect} chain={int(a.chain)} failed={len(fails)}')
    sys.exit(1 if fails else 0)


if __name__ == '__main__':
    main()
