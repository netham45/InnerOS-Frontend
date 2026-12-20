#!/bin/sh
# Builds/runs session-thread-host.c: src/session_thread.c + src/session.c over a fake guest, with a wlroots thread stalled for seconds (ThreadSanitizer).
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
if [ "${PS5WL_BUILD_ENV:-}" != 1 ]; then exec "$ROOT/env/run" sh "$0" "$@"; fi
P=$ROOT/build/host/sysroot
T=$ROOT/build/host-tests/session-thread
mkdir -p "$T"
export PKG_CONFIG_PATH=$P/lib/pkgconfig:$P/share/pkgconfig
clang -g -O1 -fsanitize=thread -DWLR_USE_UNSTABLE -I"$ROOT/compositor/src" -I"$P/include" -I"$P/include/wlroots-0.20" \
    $(pkg-config --cflags pixman-1 xkbcommon wayland-server) \
    "$ROOT/compositor/tests/session-thread-host.c" "$ROOT/compositor/src/session_thread.c" "$ROOT/compositor/src/session.c" "$ROOT/compositor/src/thread_hb.c" \
    -o "$T/session-thread-host" -L"$P/lib" -Wl,-rpath,"$P/lib" -lwlroots-0.20 $(pkg-config --libs wayland-server xkbcommon pixman-1) -lpthread
# ThreadSanitizer needs ASLR off when vm.mmap_rnd_bits=32 (kvmhost): the container needs seccomp=unconfined for personality(); see the header
# of tests/session-thread-host.c.  Where that is not possible the test runs without the sanitizer's own report of ASLR failing, so retry once plainly.
setarch "$(uname -m)" -R "$T/session-thread-host" || "$T/session-thread-host"
