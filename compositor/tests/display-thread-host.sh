#!/bin/sh
# Builds/runs display-thread-host.c: src/backend/ps5/display_thread.c over a fake VideoOut (ThreadSanitizer; see session-thread-host.sh for the ASLR note).
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
if [ "${PS5WL_BUILD_ENV:-}" != 1 ]; then exec "$ROOT/env/run" sh "$0" "$@"; fi
T=$ROOT/build/host-tests/display-thread
mkdir -p "$T"
clang -g -O1 -fsanitize=thread -I"$ROOT/compositor/src/backend/ps5" \
    "$ROOT/compositor/tests/display-thread-host.c" "$ROOT/compositor/src/backend/ps5/display_thread.c" "$ROOT/compositor/src/thread_hb.c" \
    -o "$T/display-thread-host" -lpthread
setarch "$(uname -m)" -R "$T/display-thread-host" || "$T/display-thread-host"
