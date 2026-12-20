#!/bin/sh
# Builds/runs import-service-host.c under ThreadSanitizer (see session-thread-host.sh for the ASLR note).
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
if [ "${PS5WL_BUILD_ENV:-}" != 1 ]; then exec "$ROOT/env/run" sh "$0" "$@"; fi
T=$ROOT/build/host-tests/import-service
mkdir -p "$T"
clang -g -O1 -fsanitize=thread -I"$ROOT/compositor/src/backend/ps5" \
    "$ROOT/compositor/tests/import-service-host.c" "$ROOT/compositor/src/backend/ps5/import_service.c" "$ROOT/compositor/src/thread_hb.c" -o "$T/import-service-host" -lpthread
setarch "$(uname -m)" -R "$T/import-service-host" || "$T/import-service-host"
