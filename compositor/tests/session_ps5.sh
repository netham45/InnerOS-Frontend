#!/bin/sh
# Builds and runs tests/session_ps5.c twice (with and without the RAM donation): the real session.c + session_ps5.c + Ps5Mem's donation library + Ps5Core's BOOT recipe
# against fakes of the loader library, the sce* direct-memory calls and the core.  The sources that live in the lkl-kernel tree (ABI headers, ml_lib.h, ps5/app/*.c) are
# staged into build/host/session-ps5-inputs first, because the build container only mounts this repository.
# Env: LKL_TREE (default $HOME/lkl-kernel), ML_LIB_DIR (ml_lib.h location), PS5WL_SESSION_CASE=both|donate|plain (default both).
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
IN=$ROOT/build/host/session-ps5-inputs
if [ "${PS5WL_BUILD_ENV:-}" != 1 ]; then
    LKL=${LKL_TREE:-$HOME/lkl-kernel}
    ML=${ML_LIB_DIR:-$LKL/build/ps5loader-session-loop-core6/src/include}
    for f in "$LKL/core/include/lkl_core_abi.h" "$LKL/core/include/lkl_bridge_abi.h" "$LKL/ps5/app/ps5wl_donate.c" "$LKL/ps5/app/ps5wl_donate.h" \
             "$LKL/ps5/app/ps5wl_boot_core.c" "$ML/ml_lib.h"; do
        [ -f "$f" ] || { echo "missing $f (set LKL_TREE / ML_LIB_DIR)" >&2; exit 2; }
    done
    rm -rf "$IN" && mkdir -p "$IN"
    cp "$LKL"/core/include/*.h "$LKL"/ps5/app/ps5wl_donate.[ch] "$LKL"/ps5/app/ps5wl_boot_core.c "$ML/ml_lib.h" "$IN/"
    exec "$ROOT/env/run" "$0" "$@"
fi
B=$ROOT/build/host
T=$(mktemp -d -p "$B")
trap 'rm -rf "$T"' EXIT
INC="-I$ROOT/compositor/tests/session_ps5_fakes -I$IN -I$B/sysroot/include -I$B/sysroot/include/wlroots-0.20"
COMMON="-O1 -g -std=gnu11 -Wall -Wextra -DPS5WL_PS5 -DPS5WL_SESSION=1 -D_GNU_SOURCE -DWLR_USE_UNSTABLE $INC"
SRC="$ROOT/compositor/tests/session_ps5.c $ROOT/compositor/src/session.c $ROOT/compositor/src/session_ps5.c $IN/ps5wl_boot_core.c"
LIBS="-L$B/sysroot/lib -Wl,-rpath,$B/sysroot/lib -lwayland-server"
case ${PS5WL_SESSION_CASE:-both} in both|donate|plain) ;; *) echo "unknown PS5WL_SESSION_CASE" >&2; exit 2 ;; esac
if [ "${PS5WL_SESSION_CASE:-both}" != plain ]; then
    clang $COMMON -DPS5WL_DONATE_MIB=64 -DPS5WL_DONATE_EXTENT_MIB=16 $SRC $IN/ps5wl_donate.c -o "$T/donate" $LIBS
    echo "== with donation"; "$T/donate"
fi
if [ "${PS5WL_SESSION_CASE:-both}" != donate ]; then
    clang $COMMON $SRC -o "$T/plain" $LIBS
    echo "== bring-up RAM (no donation)"; "$T/plain"
fi
