#!/bin/sh
# Host test of vtest/gpud_tsprobe.h against Zink over lavapipe (Zink recipe of zink-scanout-export-host.sh).
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
if [ "${PS5WL_BUILD_ENV:-}" != 1 ]; then exec "$ROOT/env/run" sh "$0" "$@"; fi
P=$ROOT/build/mesa/host-zink/sysroot
D=$ROOT/build/host/deps/libdrm
T=$ROOT/build/host-tests/zink
mkdir -p "$T"
export PATH=$ROOT/build/host/sysroot/bin:$PATH
clang -shared -fPIC -DBUILD_LOADER_SHIM "$ROOT/gpu-server/tests/zink-scanout-export-host.c" -o "$T/libvulkan.so.1" -ldl
clang -g -O1 -I"$P/include" -I"$ROOT/gpu-server/vtest" "$ROOT/gpu-server/tests/gpud-tsprobe.c" -o "$T/gpud-tsprobe" -L"$P/lib" -L"$D" -lEGL -ldl -Wl,-rpath,"$P/lib" -Wl,-rpath,"$D" -Wl,-rpath-link,"$D"
export ZINK_TEST_ICD=$ROOT/build/mesa/host-lavapipe/sysroot/lib/libvulkan_lvp.so
export LD_LIBRARY_PATH=$T:$ROOT/build/mesa/host-lavapipe/sysroot/lib:$ROOT/build/host/sysroot/lib:$D:$P/lib
export EGL_PLATFORM=surfaceless MESA_LOADER_DRIVER_OVERRIDE=zink LIBGL_ALWAYS_SOFTWARE=1
"$T/gpud-tsprobe"
