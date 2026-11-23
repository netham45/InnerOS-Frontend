#!/bin/sh
# The virgl capset's max_video_memory (what the guest's GLX_RENDERER_VIDEO_MEMORY_MESA / PIPE_CAP_VIDEO_MEMORY reports)
# is MiB: vrend used to hand over NVX_gpu_memory_info's KiB, so a guest saw terabytes of video memory and applications
# (Superposition: "N/A") discarded it.  Runs gpud-host (Zink on lavapipe) in env/run; needs build/gpud/host-virgl.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
if [ "${PS5WL_BUILD_ENV:-}" != 1 ]; then exec "$ROOT/env/run" sh "$0" "$@"; fi
cc -I "$ROOT/build/gpud/sources/virglrenderer-1.2.0/src" "$ROOT/conformance/tools/capsprobe.c" -o "$ROOT/build/conformance/capsprobe"
OUT=$(PROBE="$ROOT/build/conformance/capsprobe" "$ROOT/conformance/smoke.sh" x 2)
echo "$OUT"
MB=$(echo "$OUT" | sed -n 's/.*max_video_memory=\([0-9]*\).*/\1/p')
[ -n "$MB" ] && [ "$MB" -gt 0 ] && [ "$MB" -lt 1048576 ] || { echo "FAIL: max_video_memory=$MB is not a plausible MiB value (< 1 TiB, > 0)"; exit 1; }
echo "GPUD CAPS VIDEO MEMORY PASS ($MB MiB)"
