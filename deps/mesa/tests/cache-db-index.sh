#!/usr/bin/env bash
# Host test of patch 0202: builds the real src/util/mesa_cache_db.c of MESA_SOURCE_DIR and runs cache-db-index.c (heap per index entry, reads,
# removals, a reload from the files). The index before 0202 (a ralloc'd entry per cache entry in a pointer hash table) fails it.
#   deps/mesa/tests/cache-db-index.sh [MESA_SOURCE_DIR]      (default build/mesa/sources/mesa-26.2.0)
set -euo pipefail
root=$(cd "$(dirname "$0")/../../.." && pwd)
src=${1:-$root/build/mesa/sources/mesa-26.2.0}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
inc=(-I"$src/src" -I"$src/src/util" -I"$src/include" -DHAVE_PTHREAD -DHAVE_THRD_CREATE -DHAVE_STRUCT_TIMESPEC -DUTIL_ARCH_LITTLE_ENDIAN=1
     -DUTIL_ARCH_BIG_ENDIAN=0 -DHAVE_SYSCONF=1 -DHAVE_FUNC_ATTRIBUTE_PACKED=1 -DUSE_GCC_ATOMIC_BUILTINS=1)
objs=()
for f in mesa_cache_db hash_table ralloc crc32 u_debug os_misc simple_mtx u_call_once futex; do
    cc -std=gnu11 -O1 -g -w -pthread "${inc[@]}" -c "$src/src/util/$f.c" -o "$work/$f.o"; objs+=("$work/$f.o")
done
c++ -std=gnu++17 -O1 -g -w "${inc[@]}" -c "$src/src/util/u_qsort.cpp" -o "$work/qsort.o"; objs+=("$work/qsort.o")
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -pthread "${inc[@]}" -c "$root/deps/mesa/tests/cache-db-index.c" -o "$work/test.o"
c++ -o "$work/cache-db-index" "$work/test.o" "${objs[@]}" -pthread -lm
MESA_CACHE_DB_COMPACT_MBPS=0 "$work/cache-db-index"
