#!/bin/sh
# run_suite.sh SUITE JOBS: the suite directly (Zink/lavapipe) and through gpud, results under build/conformance/results/<suite>-{direct,gpud}
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
S=$1; J=${2:-8}
case $S in vk) MD=vk-direct; MG=vk-gpud;; *) MD=gles-direct; MG=gles-gpud;; esac
R=$ROOT/build/conformance/results
GPUD_HOST=${GPUD_HOST:-$ROOT/build/gpud/host-virgl-lf/gpud-host}; export GPUD_HOST
"$ROOT/env/run" python3 "$ROOT/conformance/run.py" $MD $S --resume --jobs "$J" --batch 100 --timeout 30 --out "$R/$S-direct"
"$ROOT/env/run" env GPUD_HOST="$GPUD_HOST" python3 "$ROOT/conformance/run.py" $MG $S --resume --jobs "$J" --batch 100 --timeout 30 --out "$R/$S-gpud"
