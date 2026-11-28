#!/bin/sh
# Builds/runs PS5 session host tests against fake loader, direct memory and core.
# The lkl-kernel inputs (ABI headers and ps5/app/*.c) and ml_lib.h
# are staged into build/host/session-ps5-inputs first. The default loader header is the one staged for the PS5 session ELF by compositor/tools/stage-session.sh.
# Env: LKL_TREE (default: sealed build/ps5/session-inputs); ML_LIB_DIR; PS5WL_ABI_DIR.
# PS5WL_SESSION_CASE=both|donate|window|dmap|dmap12|adaptive|adaptive8|runtime|plain (default both).
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
IN=$ROOT/build/host/session-ps5-inputs
if [ "${PS5WL_BUILD_ENV:-}" != 1 ]; then
    ML=${ML_LIB_DIR:-$ROOT/build/ps5/session-inputs/loader/include}
    # The sealed inputs the session ELF is built from (build/ps5/session-inputs:
    # core ABI headers of the sealed blob + ps5/app sources), never the live
    # lkl-kernel worktree, unless LKL_TREE explicitly selects it.
    if [ -n "${LKL_TREE:-}" ]; then ABI=$LKL_TREE/core/include; APP=$LKL_TREE/ps5/app
    else ABI=$ROOT/build/ps5/session-inputs/abi; APP=$ROOT/build/ps5/session-inputs/app; fi
    [ -z "${PS5WL_ABI_DIR:-}" ] || ABI=$PS5WL_ABI_DIR
    for f in "$ABI/lkl_core_abi.h" "$ABI/lkl_bridge_abi.h" "$APP/ps5wl_donate.c" "$APP/ps5wl_donate.h" \
             "$APP/ps5wl_boot_core.c" "$ML/ml_lib.h"; do
        [ -f "$f" ] || { echo "missing $f (run the session build first, or set LKL_TREE / ML_LIB_DIR)" >&2; exit 2; }
    done
    rm -rf "$IN" && mkdir -p "$IN"
    cp "$ABI"/*.h "$APP"/ps5wl_donate.[ch] "$APP"/ps5wl_boot_core.c "$ML/ml_lib.h" "$IN/"
    exec "$ROOT/env/run" "$0" "$@"
fi
B=$ROOT/build/host
# Inside the build container, keep fixture Unix sockets below sun_path's limit
# independently of the length of the mounted workspace path.
T=$(mktemp -d /tmp/ps5wl-session.XXXXXX)
trap 'rm -rf "$T"' EXIT
export TMPDIR=$T
INC="-I$ROOT/compositor/tests/session_ps5_fakes -I$IN -I$B/sysroot/include -I$B/sysroot/include/wlroots-0.20"
COMMON="-O1 -g -std=gnu11 -Wall -Wextra -DPS5WL_PS5 -DPS5WL_SESSION=1 -DPS5WL_BOOT_RECIPE_TEST -D_GNU_SOURCE -DWLR_USE_UNSTABLE $INC"
SRC="$ROOT/compositor/tests/session_ps5.c $ROOT/compositor/src/session.c $ROOT/compositor/src/runtime.c ${PS5WL_SESSION_SRC:-$ROOT/compositor/src/session_ps5.c} $ROOT/compositor/src/session_ps5_sys.c $ROOT/compositor/src/backend/ps5/guest_clock.c $IN/ps5wl_boot_core.c"
LIBS="-L$B/sysroot/lib -Wl,-rpath,$B/sysroot/lib -lwayland-server"
case ${PS5WL_SESSION_CASE:-both} in both|donate|window|dmap|dmap12|adaptive|adaptive8|runtime|plain) ;; *) echo "unknown PS5WL_SESSION_CASE" >&2; exit 2 ;; esac
if [ "${PS5WL_SESSION_CASE:-both}" = both ]; then
    clang -O1 -g -std=gnu11 -Wall -Wextra "$ROOT/compositor/tests/guest_clock.c" \
        "$ROOT/compositor/src/backend/ps5/guest_clock.c" -o "$T/guest-clock"
    echo "== host/guest timestamp conversion"; "$T/guest-clock"
fi
if [ "${PS5WL_SESSION_CASE:-both}" = window ]; then
    clang $COMMON -DPS5WL_DONATE_MIB=3072 -DPS5WL_DONATE_EXTENT_MIB=256 $SRC $IN/ps5wl_donate.c -o "$T/window" $LIBS
    echo "== with 3072 MiB windowed donation"; "$T/window"
fi
if [ "${PS5WL_SESSION_CASE:-both}" = dmap ]; then
    clang $COMMON -DPS5WL_PROFILE=1 -DPS5WL_DONATE_MIB=4096 -DPS5WL_DONATE_EXTENT_MIB=1024 -DPS5WL_BOOT_RESERVE_MIB=64 $SRC $IN/ps5wl_donate.c -o "$T/dmap" $LIBS
    echo "== with 4096 MiB aligned DMAP donation"; "$T/dmap"
fi
if [ "${PS5WL_SESSION_CASE:-both}" = dmap12 ]; then
    clang $COMMON -DPS5WL_DONATE_MIB=12288 -DPS5WL_DONATE_EXTENT_MIB=1024 -DPS5WL_BOOT_RESERVE_MIB=192 $SRC $IN/ps5wl_donate.c -o "$T/dmap12" $LIBS
    echo "== with 12288 MiB aligned DMAP donation, BOOT 12096 MiB, guest SSH forward disabled"; env -u PS5WL_SSH_FORWARD "$T/dmap12"
    echo "== same BOOT, native-app opt-in guest SSH TCP2222 enabled"; PS5WL_SSH_FORWARD=1 "$T/dmap12"
    echo "== same BOOT, non-1 guest SSH opt-in refused"; PS5WL_SSH_FORWARD=true "$T/dmap12"
fi
if [ "${PS5WL_SESSION_CASE:-both}" = adaptive ]; then
    clang $COMMON -DPS5WL_DONATE_MIB=12288 -DPS5WL_DONATE_EXTENT_MIB=1024 -DPS5WL_BOOT_RESERVE_MIB=192 -DPS5WL_DONATE_ADAPTIVE=1 $SRC $IN/ps5wl_donate.c -o "$T/adaptive" $LIBS
    echo "== adaptive 12 GiB target with only eleven contiguous whole GiB available"; "$T/adaptive"
fi
if [ "${PS5WL_SESSION_CASE:-both}" = adaptive8 ]; then
    ${CC:-cc} $COMMON -DPS5WL_DONATE_MIB=8192 -DPS5WL_DONATE_EXTENT_MIB=1024 -DPS5WL_BOOT_RESERVE_MIB=192 -DPS5WL_DONATE_ADAPTIVE=1 $SRC $IN/ps5wl_donate.c -o "$T/adaptive8" $LIBS
    echo "== adaptive 8 GiB donation, BOOT 8000 MiB, 192 MiB PT reserve"; "$T/adaptive8"
fi
if [ "${PS5WL_SESSION_CASE:-both}" = runtime ]; then
    clang $COMMON -DPS5WL_DONATE_MIB=5120 -DPS5WL_DONATE_EXTENT_MIB=1024 \
        -DPS5WL_BOOT_RESERVE_MIB=192 -DPS5WL_DONATE_ADAPTIVE=1 \
        "-DPS5WL_DATA_ROOT=\"${PS5WL_DATA_ROOT:-/data/ps5wl}\"" \
        $SRC $IN/ps5wl_donate.c -o "$T/runtime" $LIBS
    if [ "${PS5WL_DATA_ROOT:-/data/ps5wl}" = /data/inneros/native ]; then
        if strings "$T/runtime" | grep -F /data/ps5wl; then
            echo 'legacy path in InnerOS native session build' >&2
            exit 1
        fi
        strings "$T/runtime" | grep -F /data/inneros/native/script-input.sock >/dev/null
        echo 'InnerOS native session: strings check passed'
    fi
    echo "== default 5120/4928 plus runtime 3072/2944 and guest PID 1 poweroff"; "$T/runtime"
fi
if [ "${PS5WL_SESSION_CASE:-both}" = both ] || [ "${PS5WL_SESSION_CASE:-both}" = donate ]; then
    clang $COMMON -DPS5WL_DONATE_MIB=64 -DPS5WL_DONATE_EXTENT_MIB=16 $SRC $IN/ps5wl_donate.c -o "$T/donate" $LIBS
    echo "== with donation"; "$T/donate"
fi
if [ "${PS5WL_SESSION_CASE:-both}" = both ] || [ "${PS5WL_SESSION_CASE:-both}" = plain ]; then
    clang $COMMON $SRC -o "$T/plain" $LIBS
    echo "== bring-up RAM (no donation)"; "$T/plain"
fi
