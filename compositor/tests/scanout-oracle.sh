#!/bin/bash
set -euo pipefail
ROOT=$(cd -- "$(dirname -- "$0")/../.." && pwd)
if [[ ${PS5WL_BUILD_ENV:-} != 1 ]]; then
    exec "$ROOT/env/run" bash "$0" "$@"
fi
"$ROOT/deps/mesa/build.sh" host-model
OUT="$ROOT/build/host/scanout-oracle"
MESA="$ROOT/build/mesa/sources/mesa-26.2.0"
mkdir -p "$OUT"
clang -std=c11 -O2 -g -Wall -Wextra \
    -I"$MESA/include" -I"$MESA/src/vulkan/util" \
    -I"$ROOT/compositor/src/backend/ps5" \
    "$ROOT/compositor/tests/scanout-oracle.c" -ldl -o "$OUT/scanout-oracle"
"$OUT/scanout-oracle" "$ROOT/build/mesa/host-model/src/amd/vulkan/libvulkan_radeon.so" | tee "$OUT/result.log"
