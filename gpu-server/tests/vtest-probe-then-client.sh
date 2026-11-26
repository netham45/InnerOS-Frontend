#!/bin/sh
# A connection that connects and leaves (a socket probe) before the first real client must not break gpud: its teardown used to
# bind the vrend context of a renderer that did not exist yet ("Failed to switch GL context" aborted the host server).
# Needs build/gpud/host-virgl (ninja -C) ; runs gpud-host (Zink on lavapipe) in env/run and a raw capset client after the probe.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
if [ "${PS5WL_BUILD_ENV:-}" != 1 ]; then exec "$ROOT/env/run" sh "$0" "$@"; fi
cc -I "$ROOT/build/gpud/sources/virglrenderer-1.2.0/src" "$ROOT/conformance/tools/capsprobe.c" -o "$ROOT/build/conformance/capsprobe"
OUT=$(PRE_PROBE=1 PROBE="$ROOT/build/conformance/capsprobe" "$ROOT/conformance/smoke.sh" x 2 2>&1)
echo "$OUT"
echo "$OUT" | grep -q "capset 2 valid=1" || { echo "FAIL: the client after a bare probe connection got no capset (server died?)"; exit 1; }
echo "VTEST PROBE THEN CLIENT PASS"
