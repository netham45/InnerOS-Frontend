#!/bin/sh
# Builds and runs input-path-host.c: backend/ps5/input.c + guest_lane.c + pad_events.c + guest_clock-free fakes against the host wlroots.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
if [ "${PS5WL_BUILD_ENV:-}" != 1 ]; then exec "$ROOT/env/run" sh "$0" "$@"; fi
P=$ROOT/build/host/sysroot
T=$ROOT/build/host-tests/input
mkdir -p "$T"
export PKG_CONFIG_PATH=$P/lib/pkgconfig:$P/share/pkgconfig
clang -g -O1 -fsanitize=address,undefined -DWLR_USE_UNSTABLE -D_GNU_SOURCE -DPS5WL_PS5=1 -DPS5WL_INPUT_THREAD=0 \
    -I"$ROOT/compositor/src/backend/ps5" -I"$ROOT/compositor/src" -I"$ROOT/common/ps5log" \
    -I"$P/include" -I"$P/include/wlroots-0.20" $(pkg-config --cflags pixman-1 xkbcommon wayland-server) \
    "$ROOT/compositor/tests/input-path-host.c" "$ROOT/compositor/src/backend/ps5/input.c" "$ROOT/compositor/src/thread_hb.c" "$ROOT/compositor/src/backend/ps5/pad_events.c" \
    "$ROOT/compositor/src/backend/ps5/guest_lane.c" "$ROOT/compositor/src/guest_mouse.c" "$ROOT/compositor/src/keyroute.c" \
    -o "$T/input-path-host" -L"$P/lib" -Wl,-rpath,"$P/lib" -lwlroots-0.20 $(pkg-config --libs wayland-server xkbcommon pixman-1) -lm -ldl -lpthread
ASAN_OPTIONS=detect_leaks=0 "$T/input-path-host"
