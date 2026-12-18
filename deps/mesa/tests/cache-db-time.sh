#!/usr/bin/env bash
# Host test of patch 0124: builds the patched src/util/mesa_cache_db.c with faked clocks and checks that a full cache evicts the entries of an old build
# (used in a boot of long uptime), not those the current build wrote after a reboot. The test must fail on the unpatched file.
#   deps/mesa/tests/cache-db-time.sh [MESA_SOURCE_DIR]      (default build/mesa/sources/mesa-26.2.0; patch 0124 is applied to a scratch copy of
#                                                            mesa_cache_db.c unless the tree already carries it)
set -euo pipefail
root=$(cd "$(dirname "$0")/../../.." && pwd)
src=${1:-$root/build/mesa/sources/mesa-26.2.0}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/src/util"
cp "$src/src/util/mesa_cache_db.c" "$work/src/util/mesa_cache_db.c"
if ! grep -q mesa_cache_db_now_ns "$work/src/util/mesa_cache_db.c"; then
    (cd "$work" && patch -p1 < "$root/deps/mesa/patches/0124-ps5-cache-db-access-times-are-wall-clock.patch" >/dev/null)
fi
cp "$work/src/util/mesa_cache_db.c" "$work/patched.c"

build_and_run() { # $1 = mesa_cache_db.c to test, $2 = binary name
    local inc=(-I"$src/src/util" -I"$src/src" -I"$src/include" -DHAVE_PTHREAD -DHAVE_THRD_CREATE -DHAVE_STRUCT_TIMESPEC -DUTIL_ARCH_LITTLE_ENDIAN=1 -DUTIL_ARCH_BIG_ENDIAN=0 -DHAVE_SYSCONF=1)
    cc -std=gnu11 -O1 -g -w -pthread "${inc[@]}" -Dclock_gettime=test_clock_gettime -c "$1" -o "$work/$2-db.o"
    local objs=("$work/$2-db.o")
    for f in hash_table ralloc crc32 u_debug os_misc simple_mtx u_call_once futex; do
        cc -std=gnu11 -O1 -g -w -pthread "${inc[@]}" -c "$src/src/util/$f.c" -o "$work/$2-$f.o"; objs+=("$work/$2-$f.o")
    done
    c++ -std=gnu++17 -O1 -g -w "${inc[@]}" -c "$src/src/util/u_qsort.cpp" -o "$work/$2-qsort.o"; objs+=("$work/$2-qsort.o")
    cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -pthread "${inc[@]}" -c "$root/deps/mesa/tests/cache-db-time.c" -o "$work/$2-test.o"
    c++ -o "$work/$2" "$work/$2-test.o" "${objs[@]}" -pthread -lm
    "$work/$2"
}

build_and_run "$work/patched.c" patched

# The same file with the monotonic clock back must fail the test.
sed 's/if (clock_gettime(CLOCK_REALTIME, &ts))/if (1)/' "$work/patched.c" > "$work/mono.c"
grep -q 'if (1)' "$work/mono.c"
if build_and_run "$work/mono.c" mono >/dev/null 2>&1; then
    echo "FAIL: the monotonic clock passes the test" >&2
    exit 1
fi
echo "ok: the monotonic clock fails it"
