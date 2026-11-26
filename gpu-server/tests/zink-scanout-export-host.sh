#!/bin/sh
# Native reproduction of the PS5 scanout export decision (see the .c header).
# Needs build/mesa/host-zink (meson: -Dgallium-drivers=zink -Degl=enabled
# -Dopengl=true -Dllvm=disabled -Dplatforms= -Degl-native-platform=surfaceless
# -Dc_args="-DPS5WL_PS5_SCANOUT=1 -DPS5WL_PS5_ZINK_NO_DRM=1 -iquote gpu-server/include")
# installed to its sysroot, and the host lavapipe ICD (deps/mesa/lavapipe.py host).
# Lavapipe is only a host test driver for the export logic, never in the product.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
if [ "${PS5WL_BUILD_ENV:-}" != 1 ]; then exec "$ROOT/env/run" sh "$0" "$@"; fi
P=$ROOT/build/mesa/host-zink/sysroot
D=$ROOT/build/host/deps/libdrm
T=$ROOT/build/host-tests/zink
mkdir -p "$T"
export PATH=$ROOT/build/host/sysroot/bin:$PATH
clang -shared -fPIC -DBUILD_LOADER_SHIM "$ROOT/gpu-server/tests/zink-scanout-export-host.c" -o "$T/libvulkan.so.1" -ldl
clang -g -O1 -I"$P/include" -I"$ROOT/build/mesa/sources/mesa-26.2.0/include" -I"$ROOT/gpu-server/include" -I"$ROOT/compositor/src/backend/ps5" \
    "$ROOT/gpu-server/tests/zink-scanout-export-host.c" -o "$T/zink-export-host" -L"$P/lib" -L"$D" -lEGL -lGL -ldl \
    -Wl,--export-dynamic -Wl,-rpath,"$P/lib" -Wl,-rpath,"$D" -Wl,-rpath-link,"$D"
export ZINK_TEST_ICD=$ROOT/build/mesa/host-lavapipe/sysroot/lib/libvulkan_lvp.so
export LD_LIBRARY_PATH=$T:$ROOT/build/mesa/host-lavapipe/sysroot/lib:$ROOT/build/host/sysroot/lib:$D:$P/lib
export EGL_PLATFORM=surfaceless MESA_LOADER_DRIVER_OVERRIDE=zink LIBGL_ALWAYS_SOFTWARE=1
"$T/zink-export-host"
