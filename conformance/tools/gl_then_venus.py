#!/usr/bin/env python3
"""One gpud-host serves a GL client that runs and exits, then Venus clients: every Venus instance and its blobs must still succeed
(the R24 console state: after Superposition every Vulkan client was refused at CONTEXT_INIT).  Run via ./env/run:
  GPUD_HOST=build/gpud/host-h3d-lf/gpud-host ./env/run python3 conformance/tools/gl_then_venus.py [GL_CLIENT_BINARY] [ROUNDS]
The GL client defaults to build/conformance/s3tcpbo (conformance/tools/s3tcpbo.c)."""
import subprocess, sys, os
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import run

gl = sys.argv[1] if len(sys.argv) > 1 else str(run.ROOT / 'build/conformance/s3tcpbo')
rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 3
work = run.Path(run.ROOT / 'build/conformance/glv-w')
work.mkdir(exist_ok=True)
server = run.Server(work, open(work / 'gpud.log', 'wb'), False)
server.start()
exe, _ = run.SUITES['vk']
cases = work / 'cases.txt'
cases.write_text('dEQP-VK.api.smoke.triangle\ndEQP-VK.memory.allocation.basic.size_8KiB.forward.count_10\n'
                 'dEQP-VK.sparse_resources.buffer.ssbo.sparse_binding.aliased.size_2_24\n')
bad = 0
for r in range(rounds):
    p = subprocess.run([gl, 's3tc'], env=run.client_env('gles-gpud', server), capture_output=True, text=True, timeout=300)
    print(f'round {r}: GL client exit={p.returncode}')
    qpa = work / f'v{r}.qpa'
    v = subprocess.run([str(exe), f'--deqp-caselist-file={cases}', f'--deqp-log-filename={qpa}', '--deqp-vk-device-id=1',
                        '--deqp-watchdog=disable'], cwd=exe.parent, env=run.client_env('vk-gpud', server), capture_output=True,
                       text=True, timeout=300)
    done, _ = run.parse_qpa(qpa)
    print(f'round {r}: Venus', {k: s for k, (s, _) in done.items()})
    if not done or any(s not in ('Pass', 'NotSupported') for s, _ in done.values()) or v.returncode not in (0, 1):
        bad += 1
server.stop()
print('GL_THEN_VENUS', 'FAIL' if bad else 'PASS')
sys.exit(1 if bad else 0)
