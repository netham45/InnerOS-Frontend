#!/usr/bin/env python3
"""Host test of vrend's link jobs on programs that share ONE vertex shader (gpu-server patch 0190; the pf292 crash).

  shared-vs-wire.py --gpud PATH_TO_gpud-host [--rounds 6] [--programs 64] [--expect pass|fail]

A raw vtest client (the wire helpers of tests/vtest-virgl-lock-concurrency.py) creates one TGSI vertex shader and --programs fragment shaders in one command stream, and for each
fragment shader binds the pair and sends VIRGL_CCMD_LINK_SHADER (what the guest's glLinkProgram sends): the link jobs of the programs share the vertex shader's GL shader object and
run on the three workers at the same time (Mesa virgl guests that share a vertex shader between programs do exactly this; the GL-level client of shared-vs.py does not, its
programs each have a vertex shader of their own on the host).  gpud runs --rounds times over one shader cache directory: from round 2 on the host Mesa's GLSL cache has seen the
vertex shader's source, glCompileShader skips it (COMPILE_SKIPPED) and the first link that needs it compiles it, on a worker: two workers doing that to one shader object free and
rebuild its IR under each other (the NULL instruction list in _mesa_ast_to_hir that pf292 died of).  Then every program is drawn and the fence waited for.  A round passes when the
fences retire and gpud is still alive with no error in its log.  Prints RESULT PASS or FAIL; exit status 0 when --expect holds (--expect fail: a build without the shader locks)."""
import argparse, importlib.util, os, re, signal, struct, subprocess, sys, tempfile, time
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('virgl_fixture', HERE.parent / 'vtest-virgl-lock-concurrency.py')
fixture = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fixture)

ERRORS = re.compile(r'illegal|virgl_error|GL error|context lost|ctx lost|Error linking|Shader failed|AddressSanitizer|runtime error|Assertion|FATAL|SIGSEGV|ThreadSanitizer', re.I)
BIND_SHADER, LINK_SHADER, DRAW = 31, 52, 8


def fragment(n, k):
    # a colour that depends on the round and the program: new source text, new program, for every round
    r, g, b = (n * 37 + k * 5) % 251, (n * 11 + k * 17) % 251, (k * 3 + n) % 251
    return b'FRAG\nDCL OUT[0], COLOR\nIMM[0] FLT32 {%.4f, %.4f, %.4f, 1}\nMOV OUT[0], IMM[0]\nEND\n' % (r / 255.0, g / 255.0, b / 255.0)


def one_round(a, work, cache, n):
    env = dict(os.environ, PS5WL_GPUD_TEST_VIRGL='1', GALLIUM_DRIVER='zink', LIBGL_ALWAYS_SOFTWARE='true', EGL_PLATFORM='surfaceless', MESA_SHADER_CACHE_DIR=str(cache),
               XDG_CACHE_HOME=str(cache), MESA_DISK_CACHE_DATABASE='1', MESA_DISK_CACHE_DATABASE_NUM_PARTS='1', MESA_SHADER_CACHE_DISABLE='0', mesa_glthread='false')
    env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
    run = work / f'gpud-{n}'
    run.mkdir()
    log = (run / 'gpud.log').open('w')
    server = subprocess.Popen([a.gpud, str(run / 'vtest'), str(run / 'render')], env=env, stdout=log, stderr=log, start_new_session=True)
    ok, note = False, ''
    try:
        deadline = time.monotonic() + 10
        while not (run / 'vtest').exists():
            if server.poll() is not None or time.monotonic() >= deadline:
                raise RuntimeError('gpud did not start')
            time.sleep(0.02)
        with fixture.context(run / 'vtest', f'shared-vs-{n}') as sock:
            sock.settimeout(120)
            fixture.setup_triangle(sock, 901, 902)
            words = []
            for k in range(a.programs):
                handle = 100 + k
                words += fixture.create_shader(1, fragment(n, k), handle=handle)
                words += [BIND_SHADER | (2 << 16), 1, 0, BIND_SHADER | (2 << 16), handle, 1]
                words += [LINK_SHADER | (6 << 16), 1, handle, 0, 0, 0, 0]
            fixture.send(sock, 6, words)
            fixture.send(sock, 10)
            fixture.receive(sock, 10, 0)
            fence = None
            for k in range(a.programs):
                fence = fixture.submit_timeline_point(sock, [
                    BIND_SHADER | (2 << 16), 1, 0, BIND_SHADER | (2 << 16), 100 + k, 1,
                    7 | (8 << 16), 1 << 2, 0, 0, 0, 0, 0, 0, 0,
                    DRAW | (12 << 16), 0, 3, 4, 0, 0, 0, 0, 0, 0, 0, 0xffffffff, 0,
                ])
            fixture.wait_timeline_point(sock, fence)
            ok = True
    except BaseException as e:
        note = f'{type(e).__name__}: {e}'[:160]
    finally:
        alive = server.poll() is None
        try:
            os.killpg(server.pid, signal.SIGTERM)
            server.wait(timeout=30)
        except ProcessLookupError:
            pass
        except subprocess.TimeoutExpired:
            os.killpg(server.pid, signal.SIGKILL)
        log.close()
    bad = [l for l in (run / 'gpud.log').read_text(errors='replace').splitlines() if ERRORS.search(l)]
    print(f'round {n}: {"fences retired" if ok else "FAILED " + note}, gpud {"alive" if alive else "DEAD"}' + ''.join('\n   gpud: ' + l[:160] for l in bad[:4]))
    return ok and alive and not bad


ap = argparse.ArgumentParser()
ap.add_argument('--gpud', required=True)
ap.add_argument('--rounds', type=int, default=6)
ap.add_argument('--programs', type=int, default=64)
ap.add_argument('--expect', choices=['pass', 'fail'], default='pass')
a = ap.parse_args()
a.gpud = str(Path(a.gpud).resolve())
with tempfile.TemporaryDirectory(prefix='shared-vs-wire-') as scratch:
    work = Path(scratch)
    cache = work / 'cache'
    cache.mkdir(mode=0o700)
    results = [one_round(a, work, cache, n) for n in range(1, a.rounds + 1)]
ok = all(results)
print('RESULT', 'PASS' if ok else 'FAIL', f'({sum(results)} of {len(results)} rounds clean)')
sys.exit(0 if ok == (a.expect == 'pass') else 1)
