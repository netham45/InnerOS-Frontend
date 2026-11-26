#!/usr/bin/env python3
"""The GL limits the guest reads through gpud's virgl capset must not exceed what the host driver reports for the same state.

usage: caps_check.py GPUD_HOST_BINARY       (inside ./env/run)
Runs conformance/tools/glcaps.c (every GL_MAX/MIN/NUM/BITS pname in the GL headers + internalformat queries, core and compat profile)
once on the host driver directly (Zink on lavapipe, the harness' 'gles-direct') and once through gpud (Mesa virgl/vtest, 'gles-gpud').
For every GL_MAX_* limit: gpud <= direct, because an app that trusts a bigger value then fails host-side validation (WebGL/ANGLE/launcher
capability checks).  Mesa's virgl driver hard-codes a few values the capset cannot change; they are listed in GUEST_HARDCODED with the line
of virgl_screen.c that fixes them, so a new offender cannot hide there.
Build the client: cc conformance/tools/glcaps.c -o build/conformance/glcaps -lEGL -lGL -ldl
"""
import re, subprocess, sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import run

ROOT = Path(__file__).resolve().parents[1]
CLIENT = ROOT / 'build/conformance/glcaps'
LINE = re.compile(r'^(GL_\w+) 0x[0-9a-f]+ i=(-?\d+),(-?\d+) e=([0-9a-f]+)')

# virgl_screen.c in the guest Mesa ignores the capset for these (virgl_screen_get_param / get_shader_param):
GUEST_HARDCODED = {
    'GL_MAX_VARYING_VECTORS': 'PIPE_CAP_MAX_VARYINGS = 32 when glsl_level >= 150',
    'GL_MAX_VARYING_COMPONENTS': 'PIPE_CAP_MAX_VARYINGS = 32 when glsl_level >= 150',
    'GL_MAX_VARYING_FLOATS': 'PIPE_CAP_MAX_VARYINGS = 32 when glsl_level >= 150',
    'GL_MAX_TRANSFORM_FEEDBACK_SEPARATE_COMPONENTS': 'max_stream_output_separate_components = 16*4',
}


def dump(mode, profile, server):
    env = run.client_env(mode, server)
    p = subprocess.run([str(CLIENT), profile], env=env, capture_output=True, text=True, timeout=300)
    assert p.returncode == 0, '%s %s: glcaps exit %d: %s' % (mode, profile, p.returncode, p.stdout[-300:] + p.stderr[-300:])
    return {m.group(1): (int(m.group(2)), int(m.group(4), 16)) for m in map(LINE.match, p.stdout.split('\n')) if m}


def main():
    run.GPUD = Path(sys.argv[1])
    work = ROOT / 'build/conformance/caps-w'
    work.mkdir(parents=True, exist_ok=True)
    server = run.Server(work, open(work / 'gpud.log', 'wb'), False)
    server.start()
    bad, checked = [], 0
    try:
        for profile in ('core', 'compat'):
            direct, gpud = dump('gles-direct', profile, None), dump('gles-gpud', profile, server)
            for name, (host, host_err) in sorted(direct.items()):
                if not name.startswith('GL_MAX_') or host_err or name not in gpud:
                    continue
                guest, guest_err = gpud[name]
                checked += 1
                if guest_err:
                    bad.append('%s %s: gpud query errors 0x%x (host %d)' % (profile, name, guest_err, host))
                elif guest > host and name not in GUEST_HARDCODED:
                    bad.append('%s %s: guest sees %d, the host driver only %d' % (profile, name, guest, host))
            print('%-6s %d host limits, %d through gpud' % (profile, len(direct), len(gpud)))
    finally:
        server.stop()
    for b in bad:
        print('FAIL', b)
    print('%d GL_MAX_* limits checked, %d over-reporting' % (checked, len(bad)))
    sys.exit(1 if bad else 0)


main()
