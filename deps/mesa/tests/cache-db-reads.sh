#!/usr/bin/env bash
# Host tests of patches 0129, 0133 and 0217: builds the real src/util/mesa_cache_db.c (patches 0124, 0129, 0133 and 0217 applied to a scratch copy unless the tree carries them).
# cache-db-reads.c (0129, with a slow file system): an owned database's hits do not hold the lock across the read, readers racing compactions get their own entry or a
# miss, the access times reach the index file; the tree without 0129 must fail it.  cache-db-compact.c (0133): lookups and writes run beside a compaction of a database
# at its size limit, on real files; the reads test must pass with 0133 as well.
#   deps/mesa/tests/cache-db-reads.sh [MESA_SOURCE_DIR]      (default build/mesa/sources/mesa-26.2.0)
set -euo pipefail
root=$(cd "$(dirname "$0")/../../.." && pwd)
src=${1:-$root/build/mesa/sources/mesa-26.2.0}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
san=()                                 # SAN=address,undefined or SAN=thread: the same test under a sanitizer
[ -z "${SAN:-}" ] || san=(-fsanitize="$SAN")

prepare() { # $1 = directory, $2 = 1 to apply 0129, 0133 and 0217 as well
    mkdir -p "$1/src/util"
    cp "$src/src/util/mesa_cache_db.c" "$src/src/util/mesa_cache_db.h" "$1/src/util/"
    if ! grep -q mesa_cache_db_now_ns "$1/src/util/mesa_cache_db.c"; then
        (cd "$1" && patch -p1 < "$root/deps/mesa/patches/0124-ps5-cache-db-access-times-are-wall-clock.patch" >/dev/null)
    fi
    if [ "$2" = 1 ] && ! grep -q mesa_cache_db_read_owned "$1/src/util/mesa_cache_db.c"; then
        (cd "$1" && patch -p1 < "$root/deps/mesa/patches/0129-ps5-cache-db-owned-hits-read-without-the-lock.patch" >/dev/null)
    fi
    if [ "$2" = 1 ] && ! grep -q mesa_db_compact_owned "$1/src/util/mesa_cache_db.c"; then
        (cd "$1" && patch -p1 < "$root/deps/mesa/patches/0133-ps5-cache-db-owned-writes-and-compaction-beside-the-readers.patch" >/dev/null)
    fi
    if [ "$2" = 1 ] && ! grep -q mesa_db_write_due_times "$1/src/util/mesa_cache_db.c"; then
        (cd "$1" && patch -p1 < "$root/deps/mesa/patches/0217-ps5-cache-db-hits-write-no-access-times.patch" >/dev/null)
    fi
}

build_and_run() { # $1 = prepared directory, $2 = binary name, $3 = the test's source (default cache-db-reads.c)
    # ThreadSanitizer cannot see Mesa's futex-based simple_mtx (futex.h turns it off for THREAD_SANITIZER) and glibc's mtx_lock calls pthread_mutex_lock inside libc: under SAN=thread
    # Mesa's own pthread-based path is used
    local thrd=-DHAVE_THRD_CREATE
    [ "${SAN:-}" = thread ] && thrd=-DTHREAD_SANITIZER=1
    local inc=(-I"$1/src" -I"$1/src/util" -I"$src/src/util" -I"$src/src" -I"$src/include" -DHAVE_PTHREAD $thrd -DHAVE_STRUCT_TIMESPEC
               -DUTIL_ARCH_LITTLE_ENDIAN=1 -DUTIL_ARCH_BIG_ENDIAN=0 -DHAVE_SYSCONF=1 -DHAVE_FUNC_ATTRIBUTE_PACKED=1 -DUSE_GCC_ATOMIC_BUILTINS=1)   # PACKED: the file entries are packed (28 bytes), p_atomic_*: the release/acquire builtins, as in the Mesa build
    # no _FORTIFY_SOURCE: its inline pread/fread wrappers call __pread_chk/fread themselves, past the -D hooks below
    cc -std=gnu11 -O1 -g -w -pthread "${san[@]}" -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 "${inc[@]}" -Dclock_gettime=test_clock_gettime -Dpread=test_pread -Dfread=test_fread \
        -c "$1/src/util/mesa_cache_db.c" -o "$work/$2-db.o"
    local objs=("$work/$2-db.o")
    if [ "${SAN:-}" = thread ]; then      # mtx_lock and friends from Mesa's own sources (calls ThreadSanitizer sees), not glibc's
        cc -std=gnu11 -O1 -g -w -pthread "${san[@]}" "${inc[@]}" -c "$src/src/c11/impl/threads_posix.c" -o "$work/$2-threads.o"; objs+=("$work/$2-threads.o")
    fi
    for f in hash_table ralloc crc32 u_debug os_misc simple_mtx u_call_once futex; do
        cc -std=gnu11 -O1 -g -w -pthread "${san[@]}" "${inc[@]}" -c "$src/src/util/$f.c" -o "$work/$2-$f.o"; objs+=("$work/$2-$f.o")
    done
    c++ -std=gnu++17 -O1 -g -w "${san[@]}" "${inc[@]}" -c "$src/src/util/u_qsort.cpp" -o "$work/$2-qsort.o"; objs+=("$work/$2-qsort.o")
    cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -pthread "${san[@]}" "${inc[@]}" -c "$root/deps/mesa/tests/${3:-cache-db-reads.c}" -o "$work/$2-test.o"
    c++ -o "$work/$2.bin" "$work/$2-test.o" "${objs[@]}" -pthread -lm "${san[@]}"
    MALLOC_PERTURB_=190 "$work/$2.bin"       # fresh heap memory is 0xbe, not zero: an entry field nobody initialised (time_dirty once) shows up as garbage
}

prepare "$work/new" 1
if [ -z "${COMPACT_ONLY:-}" ]; then      # COMPACT_ONLY=1: the compaction test alone (the mutants of 0133 are run this way)
    prepare "$work/old" 0
    build_and_run "$work/new" new
    if build_and_run "$work/old" old >"$work/old.log" 2>&1; then
        echo "FAIL: the database without patch 0129 passes the test" >&2
        exit 1
    fi
    echo "ok: without the patch it fails ($(grep -m1 -E 'took 300 ms|FAIL' "$work/old.log" | cut -c1-120))"
fi
build_and_run "$work/new" compact cache-db-compact.c
