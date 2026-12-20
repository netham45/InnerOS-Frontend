#!/bin/sh
# Builds/runs thread-hb-host.c under ThreadSanitizer (see session-thread-host.sh for the ASLR note).
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
if [ "${PS5WL_BUILD_ENV:-}" != 1 ]; then exec "$ROOT/env/run" sh "$0" "$@"; fi
T=$ROOT/build/host-tests/thread-hb
mkdir -p "$T"
clang -g -O1 -fsanitize=thread -I"$ROOT/compositor/src" \
    "$ROOT/compositor/tests/thread-hb-host.c" "$ROOT/compositor/src/thread_hb.c" -o "$T/thread-hb-host" -lpthread
setarch "$(uname -m)" -R "$T/thread-hb-host" || "$T/thread-hb-host"
