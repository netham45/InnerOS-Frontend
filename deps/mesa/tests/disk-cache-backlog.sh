#!/usr/bin/env bash
# Host test of patch 0110: builds disk-cache-backlog.c around the real backlog functions of the patched src/util/disk_cache.c.
#   deps/mesa/tests/disk-cache-backlog.sh [MESA_SOURCE_DIR]      (default build/mesa/sources/mesa-26.2.0; the patch is applied to a scratch copy
#                                                                 of disk_cache.c unless the tree already carries it)
set -euo pipefail
root=$(cd "$(dirname "$0")/../../.." && pwd)
src=${1:-$root/build/mesa/sources/mesa-26.2.0}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/src/util"
cp "$src/src/util/disk_cache.c" "$work/src/util/disk_cache.c"
if ! grep -q DISK_CACHE_PROCESS_QUEUED_BYTES_MAX "$work/src/util/disk_cache.c"; then
    (cd "$work" && patch -p1 < "$root/deps/mesa/patches/0110-ps5-disk-cache-process-wide-write-backlog-cap.patch" >/dev/null)
fi
# from the bound's definition to the end of cache_reserve_put_bytes
awk '/^#define DISK_CACHE_QUEUED_BYTES_MAX/ {on=1} on {print} on && /^cache_reserve_put_bytes/ {r=1} on && r && /^}/ {exit}' \
    "$work/src/util/disk_cache.c" > "$work/backlog.inc"
grep -q cache_reserve_put_bytes "$work/backlog.inc" && grep -q disk_cache_process_backlog_bytes "$work/backlog.inc"
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -pthread -I"$work" -o "$work/t" "$root/deps/mesa/tests/disk-cache-backlog.c"
"$work/t"
