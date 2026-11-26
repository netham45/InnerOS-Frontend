#!/bin/bash
set -euo pipefail
ROOT=$(cd -- "$(dirname -- "$0")/.." && pwd)
# The compositor runs against a specific frozen core blob, not whatever ABI
# happens to be checked out in lkl-kernel today. Require its own receipt and
# stage ONLY the blob-sealed ABI headers; a mismatch must stop the build.
if [[ ${PS5WL_BUILD_ENV:-} != 1 && ${1:-host} == ps5 && ${PS5WL_SESSION:-false} == true ]]; then
    [[ -n ${PS5WL_CORE_ABI_SEAL:-} && -n ${PS5WL_CORE_BLOB:-} ]] ||
        { echo "PS5 session requires PS5WL_CORE_ABI_SEAL and PS5WL_CORE_BLOB from the same frozen blob" >&2; exit 2; }
    in=$ROOT/build/ps5/session-inputs
    python3 "$ROOT/compositor/tools/stage-core-abi.py" \
        "$PS5WL_CORE_ABI_SEAL" "$PS5WL_CORE_BLOB" "$in/abi"
    PS5WL_CORE_BLOB_SHA=$(sha256sum "$PS5WL_CORE_BLOB")
    export PS5WL_CORE_BLOB_SHA=${PS5WL_CORE_BLOB_SHA%% *}
    lkl=${LKL_TREE:-$HOME/lkl-kernel}
    recipe=$lkl/ps5/app/ps5wl_boot_core.c
    [[ -f $recipe ]] || { echo "Missing PS5 BOOT recipe: $recipe" >&2; exit 1; }
    mkdir -p "$in/app"
    if ! cmp -s "$recipe" "$in/app/ps5wl_boot_core.c"; then
        cp "$recipe" "$in/app/ps5wl_boot_core.c"
        echo "Staged PS5 BOOT recipe from $recipe ($(sha256sum "$recipe"))"
    fi
fi
if [[ ${PS5WL_BUILD_ENV:-} == 1 && ${1:-host} == ps5 && ${PS5WL_SESSION:-false} == true ]]; then
    [[ -n ${PS5WL_CORE_BLOB_SHA:-} ]] ||
        { echo "PS5 session build refused without verified target blob SHA" >&2; exit 2; }
    python3 "$ROOT/compositor/tools/stage-core-abi.py" --verify-staged \
        "$ROOT/build/ps5/session-inputs/abi" "$PS5WL_CORE_BLOB_SHA"
    python3 "$ROOT/compositor/tools/stage-core-abi.py" --verify-gpu-ops \
        "$ROOT/build/ps5/session-inputs/abi" "$ROOT/compositor/src/lkl_gpu_host_ops.h"
fi
if [[ ${PS5WL_BUILD_ENV:-} != 1 ]]; then
    if [[ ! -x "$ROOT/env/run" ]]; then
        echo "Missing build container entrypoint: $ROOT/env/run" >&2
        exit 1
    fi
    exec "$ROOT/env/run" "$0" "$@"
fi
MODE=${1:-host}
if [[ $# -gt 1 || ( $MODE != host && $MODE != ps5 ) ]]; then
    echo "Usage: $0 host|ps5" >&2
    exit 2
fi
PREFIX="$ROOT/build/$MODE/sysroot"
OUT="$ROOT/build/$MODE/compositor"
if [[ ${PS5WL_SANITIZE:-false} == true ]]; then
    [[ $MODE == host ]] || { echo 'PS5WL_SANITIZE is host-only' >&2; exit 2; }
    OUT="$ROOT/build/host/compositor-sanitize"
    export PKG_CONFIG_PATH="$ROOT/build/host/pulse-sanitize/sysroot/lib/pkgconfig"
else
    export PKG_CONFIG_PATH=
fi
export PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig:$PREFIX/share/pkgconfig"
export PKG_CONFIG_SYSROOT_DIR=
export PATH="$ROOT/build/host/sysroot/bin:$PATH"
args=(--prefix="$PREFIX" --libdir=lib --buildtype=debugoptimized --wrap-mode=nodownload)
if [[ ${PS5WL_SANITIZE:-false} == true ]]; then
    args+=(-Db_sanitize=address,undefined -Db_lundef=false)
fi
cross_signature=
if [[ ! -f "$PREFIX/lib/pkgconfig/wlroots-0.20.pc" ]]; then
    echo "Missing pinned $MODE wlroots sysroot ($PREFIX); run make deps-$MODE first." >&2
    exit 1
fi
if [[ $MODE == ps5 ]]; then
    if [[ ! -f "$ROOT/build/ps5/cross.ini" || ! -f "$ROOT/build/ps5/native.ini" ]]; then
        echo "Missing PS5 cross/native file; run make deps-ps5 (cross/setup.sh generates these files)." >&2
        exit 1
    fi
    if [[ ${PS5WL_VIDEOOUT_ONLY:-false} != true && ${PS5WL_SESSION:-false} == true &&
          ! -f "$PREFIX/lib/pkgconfig/virglrenderer-embed.pc" ]]; then
        echo "Missing PS5 virglrenderer; run deps/virglrenderer/build.sh ps5 first." >&2
        exit 1
    fi
    source "$ROOT/toolchain/env.sh"
    "$ROOT/cross/bootstrap-compat.sh"
    cross_signature=$(sha256sum "$ROOT/build/ps5/cross.ini" "$ROOT/build/ps5/native.ini" \
        "$ROOT/cross/compiler.sh" "$ROOT/cross/public-loader.dyn" \
        "$ROOT/build/ps5/runtime/libps5wl-fd-compat.a")
    args+=(--cross-file "$ROOT/build/ps5/cross.ini" --native-file "$ROOT/build/ps5/native.ini" --default-library=static)
    args+=("-Dconsole_test_seconds=${PS5WL_TEST_SECONDS:-0}")
    args+=("-Dvideoout_only=${PS5WL_VIDEOOUT_ONLY:-false}")
    args+=("-Dpower=${PS5WL_POWER:-true}")
    args+=("-Dpower_trace=${PS5WL_POWER_TRACE:-false}")
    args+=("-Dps5_renderer=${PS5WL_RENDERER:-vulkan}")
    args+=("-Dconsole_log_port=${PS5WL_LOG_PORT:-9530}")
    [[ ${PS5WL_PROFILE:-0} == 0 || ${PS5WL_PROFILE:-0} == 1 ]] ||
        { echo 'PS5WL_PROFILE must be 0 or 1' >&2; exit 2; }
    args+=("-Dprofile=$([[ ${PS5WL_PROFILE:-0} == 1 ]] && echo true || echo false)")
    [[ ${PS5WL_MESA_CACHE_STATS:-false} == false || ${PS5WL_MESA_CACHE_STATS:-false} == true ]] ||
        { echo 'PS5WL_MESA_CACHE_STATS must be false or true' >&2; exit 2; }
    args+=("-Dmesa_cache_stats=${PS5WL_MESA_CACHE_STATS:-false}")
    args+=("-Dinput_correlation=${PS5WL_INPUT_CORRELATION:-false}")
    args+=("-Dlog_verbose=${PS5WL_LOG_VERBOSE:-false}")
    args+=("-Dzc_trace=${PS5WL_ZC_TRACE:-false}" "-Dradv_debug=${PS5WL_RADV_DEBUG:-}")
    args+=("-Ddisplay_pipe=${PS5WL_DISPLAY_PIPE:-false}")
    args+=("-Dflip_timing=${PS5WL_FLIP_TIMING:-false}" "-Didle_flip_lead_us=${PS5WL_IDLE_FLIP_LEAD_US:-4000}")
    if [[ ${PS5WL_SESSION:-false} == true ]]; then
        # Guest-session build (ps5wl owns the Linux guest; docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 6.2).  Inputs come from the lkl-kernel tree and the patched loader
        # tree; compositor/tools/stage-session.sh copies them into build/ps5/session-inputs (the build container only mounts this repository).
        IN="$ROOT/build/ps5/session-inputs"
        for f in loader/ml_lib1060.c loader/include/ml_lib.h abi/lkl_core_abi.h app/ps5wl_boot_core.c; do
            [[ -f $IN/$f ]] || { echo "Missing $IN/$f; run compositor/tools/stage-session.sh first." >&2; exit 1; }
        done
        args+=(-Dsession=true "-Dloader_src_dir=$IN/loader" "-Dcore_abi_dir=$IN/abi"
               "-Dsession_boot_c=$IN/app/ps5wl_boot_core.c")
        args+=(-Ddonate_mib=0 "-Dboot_reserve_mib=${PS5WL_BOOT_RESERVE_MIB:-0}" "-Ddonate_adaptive=${PS5WL_DONATE_ADAPTIVE:-false}") # explicit: Meson retains omitted prior options
        if [[ ${PS5WL_DONATE_MIB:-0} -gt 0 ]]; then
            [[ -f $IN/app/ps5wl_donate.c ]] || { echo "Missing $IN/app/ps5wl_donate.c" >&2; exit 1; }
            args+=("-Ddonate_mib=$PS5WL_DONATE_MIB" "-Ddonate_extent_mib=${PS5WL_DONATE_EXTENT_MIB:-16}" "-Ddonate_c=$IN/app/ps5wl_donate.c")
        fi
        OUT="$ROOT/build/ps5/compositor-session"
    fi
else
    export CC=clang CXX=clang++ AR=llvm-ar RANLIB=llvm-ranlib
    export LDFLAGS="-fuse-ld=lld -Wl,-rpath,$PREFIX/lib"
fi
if [[ -f "$OUT/meson-private/coredata.dat" ]]; then
    if [[ $MODE == ps5 && ( ! -f "$OUT/.ps5wl-toolchain" ||
            $(<"$OUT/.ps5wl-toolchain") != "$cross_signature" ||
            ! -f "$OUT/.ps5wl-options-schema" ||
            $(<"$OUT/.ps5wl-options-schema") != "$(sha256sum "$ROOT/compositor/meson.options")" ) ]]; then
        # Meson caches option bounds as well as compiler paths; wipe on either change.
        args+=(--wipe)
    else
        args+=(--reconfigure --clearcache)
    fi
fi
meson setup "$OUT" "$ROOT/compositor" "${args[@]}"
if [[ $MODE == ps5 ]]; then
    printf '%s\n' "$cross_signature" >"$OUT/.ps5wl-toolchain"
    sha256sum "$ROOT/compositor/meson.options" >"$OUT/.ps5wl-options-schema"
    clang "$ROOT/compositor/src/backend/ps5/keymap-gen.c" \
        -I"$ROOT/build/host/sysroot/include" -L"$ROOT/build/host/sysroot/lib" \
        -Wl,-rpath,"$ROOT/build/host/sysroot/lib" -lxkbcommon -o "$OUT/keymap-gen"
    "$OUT/keymap-gen" "$ROOT/build/host/sysroot/share/X11/xkb" "$OUT/ps5wl-keymap.h"
fi
meson compile -C "$OUT" -j "${JOBS:-$(getconf _NPROCESSORS_ONLN)}"
echo "Built $OUT/ps5wl"
