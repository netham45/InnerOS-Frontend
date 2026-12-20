#!/bin/sh
# Builds/runs dmabuf-ready-host.c under ThreadSanitizer (see session-thread-host.sh for the ASLR note).
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
if [ "${PS5WL_BUILD_ENV:-}" != 1 ]; then exec "$ROOT/env/run" sh "$0" "$@"; fi
T=$ROOT/build/host-tests/dmabuf-ready
mkdir -p "$T"
clang -g -O1 -fsanitize=thread -I"$ROOT/compositor/src/backend/ps5" \
    "$ROOT/compositor/tests/dmabuf-ready-host.c" "$ROOT/compositor/src/backend/ps5/dmabuf_ready.c" "$ROOT/compositor/src/thread_hb.c" \
    -o "$T/dmabuf-ready-host" -lpthread
setarch "$(uname -m)" -R "$T/dmabuf-ready-host" || "$T/dmabuf-ready-host"
