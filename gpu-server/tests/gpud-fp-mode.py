#!/usr/bin/env python3
"""Host check that gpud runs vrend/Mesa with the default floating-point mode when its process starts with FTZ/DAZ (the PS5's).

vrend carries integer shader data as float bit patterns, so a compiler that folds those constants with denormals flushed turns every integer
1..0x7fffff into 0 (conformance/tools/intexport3.c: constant outputs BAD for 1, 2, 16, 1000, 0x7fffff, 0x80000001 -> 0x80000000).  This runs
intexport3 through gpud (in-place, Zink on lavapipe) with LD_PRELOAD setting MXCSR FTZ|DAZ in the gpud process.
  with the fix:    PASS (0 mismatches), and the gpud log has 'gpud fp-mode: client thread MXCSR'
  without it (GPUD_INPLACE=<a gpud-host-inplace built before ps5wl_fpmode.h>): FAIL, 64 mismatches
Run:  env/run python3 gpu-server/tests/gpud-fp-mode.py   (needs build/conformance/intexport3 and the conformance host build)"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'conformance'))
import run  # noqa: E402

work = ROOT / 'build/gpud-fp-mode-test'
shutil.rmtree(work, ignore_errors=True)
work.mkdir(parents=True)
shim = work / 'daz.so'
subprocess.run([os.environ.get('CC', 'cc'), '-shared', '-fPIC', str(ROOT / 'gpu-server/tests/gpud-fp-mode.c'), '-o', str(shim)], check=True)
probe = ROOT / 'build/conformance/intexport3'
assert probe.exists(), 'build it: cc conformance/tools/intexport3.c -o build/conformance/intexport3 -lEGL -lGL -ldl'

orig = run.server_env
run.server_env = lambda base: {**orig(base), 'LD_PRELOAD': str(shim)}
log = open(work / 'gpud.log', 'ab')
server = run.Server(work, log, True, True)
server.start()
try:
    result = subprocess.run([str(probe)], env=run.client_env('gles-gpud', server), capture_output=True, text=True, timeout=300)
finally:
    server.stop()
print(result.stdout[-1500:])
if 'PASS (0 mismatches)' not in result.stdout:
    sys.exit('FAIL: integer constants were changed (gpud threads ran with FTZ/DAZ)')
if b'gpud fp-mode: client thread MXCSR' not in (work / 'gpud.log').read_bytes():
    sys.exit('FAIL: the gpud log does not show the MXCSR line')
print('PASS gpud threads run with the default floating-point mode under an FTZ/DAZ process')
