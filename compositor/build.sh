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
    if [[ ${PS5WL_VIDEOOUT_ONLY:-false} != true &&
          ! -f "$PREFIX/lib/pkgconfig/ps5wl-gpud.pc" ]]; then
        echo "Missing PS5 GPU server; run env/run python3 gpu-server/build.py ps5 first." >&2
        exit 1
    fi
    [[ ${PS5WL_GPUD_HOST3D:-0} == 0 || ${PS5WL_GPUD_HOST3D:-0} == 1 ]] ||
        { echo 'PS5WL_GPUD_HOST3D must be 0 or 1' >&2; exit 2; }
    [[ ${PS5WL_GPUD_SUBMIT_PC_PROFILE:-0} == 0 || ${PS5WL_GPUD_SUBMIT_PC_PROFILE:-0} == 1 ]] ||
        { echo 'PS5WL_GPUD_SUBMIT_PC_PROFILE must be 0 or 1' >&2; exit 2; }
    [[ ${PS5WL_GPUD_PHASE_HIST:-0} == 0 || ${PS5WL_GPUD_PHASE_HIST:-0} == 1 ]] ||
        { echo 'PS5WL_GPUD_PHASE_HIST must be 0 or 1' >&2; exit 2; }
    [[ ${PS5WL_GPUD_DRAW_SECTIONS:-0} == 0 || ${PS5WL_GPUD_DRAW_SECTIONS:-0} == 1 ]] ||
        { echo 'PS5WL_GPUD_DRAW_SECTIONS must be 0 or 1' >&2; exit 2; }
    [[ ${PS5WL_GPUD_LOG_FWD:-0} == 0 || ${PS5WL_GPUD_LOG_FWD:-0} == 1 ]] ||
        { echo 'PS5WL_GPUD_LOG_FWD must be 0 or 1' >&2; exit 2; }
    [[ ${PS5WL_GPUD_CAPTURE:-0} == 0 || ${PS5WL_GPUD_CAPTURE:-0} == 1 ]] ||
        { echo 'PS5WL_GPUD_CAPTURE must be 0 or 1' >&2; exit 2; }
    [[ ${PS5WL_GPUD_PMEM_STATS:-0} == 0 || ${PS5WL_GPUD_PMEM_STATS:-0} == 1 ]] ||
        { echo 'PS5WL_GPUD_PMEM_STATS must be 0 or 1' >&2; exit 2; }
    gpud_verify_flags=()
    if [[ ${PS5WL_GPUD_HOST3D:-0} == 1 ]]; then
        gpud_verify_flags+=(--host3d)
    fi
    if [[ ${PS5WL_GPUD_SUBMIT_PC_PROFILE:-0} == 1 ]]; then
        gpud_verify_flags+=(--submit-pc-profile)
    fi
    if [[ ${PS5WL_GPUD_PHASE_HIST:-0} == 1 ]]; then
        gpud_verify_flags+=(--phase-hist)
    fi
    if [[ ${PS5WL_GPUD_DRAW_SECTIONS:-0} == 1 ]]; then
        gpud_verify_flags+=(--draw-sections)
    fi
    if [[ ${PS5WL_GPUD_LOG_FWD:-0} == 1 ]]; then
        gpud_verify_flags+=(--log-fwd)
    fi
    if [[ ${PS5WL_GPUD_CAPTURE:-0} == 1 ]]; then
        gpud_verify_flags+=(--capture)
    fi
    if [[ ${PS5WL_GPUD_PMEM_STATS:-0} == 1 ]]; then
        gpud_verify_flags+=(--pmem-stats)
    fi
    if [[ ${PS5WL_VIDEOOUT_ONLY:-false} != true ]]; then
        # The gpud archive may be from an older installer even when Meson sees
        # a valid pkg-config file. Refuse mismatched sources or patched vrend.
        python3 "$ROOT/gpu-server/build.py" ps5 --verify "${gpud_verify_flags[@]}"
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
    [[ ${PS5WL_ALLOC_SITE_PROFILE:-false} == false || ${PS5WL_ALLOC_SITE_PROFILE:-false} == true ]] ||
        { echo 'PS5WL_ALLOC_SITE_PROFILE must be false or true' >&2; exit 2; }
    args+=("-Dalloc_site_profile=${PS5WL_ALLOC_SITE_PROFILE:-false}")
    [[ ${PS5WL_ALLOC_CENSUS:-false} == false || ${PS5WL_ALLOC_CENSUS:-false} == true ]] ||
        { echo 'PS5WL_ALLOC_CENSUS must be false or true' >&2; exit 2; }
    args+=("-Dalloc_census=${PS5WL_ALLOC_CENSUS:-false}")
    [[ ${PS5WL_PROCESS_ALLOC:-false} == false || ${PS5WL_PROCESS_ALLOC:-false} == true ]] ||
        { echo 'PS5WL_PROCESS_ALLOC must be false or true' >&2; exit 2; }
    [[ ${PS5WL_PROCESS_ALLOC_ARENA_MIB:-1024} =~ ^[0-9]+$ ]] ||
        { echo 'PS5WL_PROCESS_ALLOC_ARENA_MIB must be an integer (MiB)' >&2; exit 2; }
    if [[ ${PS5WL_PROCESS_ALLOC:-false} == true && ! -f "$PREFIX/lib/pkgconfig/mimalloc.pc" ]]; then
        echo "Missing pinned mimalloc ($PREFIX); run deps/ps5/build.sh --only mimalloc first." >&2
        exit 1
    fi
    # explicit: Meson retains omitted prior options
    args+=("-Dprocess_alloc=${PS5WL_PROCESS_ALLOC:-false}" "-Dprocess_alloc_arena_mib=${PS5WL_PROCESS_ALLOC_ARENA_MIB:-1024}")
    args+=("-Dinput_correlation=${PS5WL_INPUT_CORRELATION:-false}")
    args+=("-Dlog_verbose=${PS5WL_LOG_VERBOSE:-false}")
    args+=("-Dzc_trace=${PS5WL_ZC_TRACE:-false}" "-Dradv_debug=${PS5WL_RADV_DEBUG:-}")
    args+=("-Ddisplay_pipe=${PS5WL_DISPLAY_PIPE:-false}")
    args+=("-Dflip_timing=${PS5WL_FLIP_TIMING:-false}" "-Didle_flip_lead_us=${PS5WL_IDLE_FLIP_LEAD_US:-4000}")
    args+=("-Dgpu_flexible_delta_mib=${PS5WL_GPU_FLEXIBLE_DELTA_MIB:-409}"
           "-Dgpu_direct_reserve_mib=${PS5WL_GPU_DIRECT_RESERVE_MIB:-512}" "-Dvenus_pool_mib=${PS5WL_VENUS_POOL_MIB:-512}")
    if [[ ${PS5WL_SESSION:-false} == true ]]; then
        # Guest-session build (ps5wl owns the Linux guest; docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 6.2).  Inputs come from the lkl-kernel tree and the patched loader
        # tree; compositor/tools/stage-session.sh copies them into build/ps5/session-inputs (the build container only mounts this repository).
        IN="$ROOT/build/ps5/session-inputs"
        for f in loader/ml_lib1060.c loader/include/ml_lib.h abi/lkl_core_abi.h app/ps5wl_boot_core.c app/ps5wl_rammap.c app/ps5wl_rammap.h; do
            [[ -f $IN/$f ]] || { echo "Missing $IN/$f; run compositor/tools/stage-session.sh first." >&2; exit 1; }
        done
        args+=(-Dsession=true "-Dloader_src_dir=$IN/loader" "-Dcore_abi_dir=$IN/abi"
               "-Dsession_boot_c=$IN/app/ps5wl_boot_core.c" "-Drammap_c=$IN/app/ps5wl_rammap.c")
        # Adaptive desktop sessions need a Venus direct-memory pool; without
        # this explicit default a manually staged payload silently falls back
        # to flexible SHM and loses Vulkan contexts under benchmark load.
        venus_pool_default=false
        if [[ ${PS5WL_DONATE_ADAPTIVE:-false} == true && ${PS5WL_DONATE_MIB:-0} -ge 2048 ]]; then
            venus_pool_default=true
        fi
        args+=(-Ddonate_mib=0 "-Dboot_reserve_mib=${PS5WL_BOOT_RESERVE_MIB:-0}" "-Ddonate_adaptive=${PS5WL_DONATE_ADAPTIVE:-false}" "-Dvenus_direct_pool=${PS5WL_VENUS_DIRECT_POOL:-$venus_pool_default}") # explicit: Meson retains omitted prior options
        if [[ ${PS5WL_DONATE_MIB:-0} -gt 0 ]]; then
            [[ -f $IN/app/ps5wl_donate.c ]] || { echo "Missing $IN/app/ps5wl_donate.c" >&2; exit 1; }
            args+=("-Ddonate_mib=$PS5WL_DONATE_MIB" "-Ddonate_extent_mib=${PS5WL_DONATE_EXTENT_MIB:-16}" "-Ddonate_c=$IN/app/ps5wl_donate.c")
        fi
        # GPU balloon (needs a core with LKL_CTL_BALLOON; see compositor/meson.options): PS5WL_BALLOON=true, PS5WL_BALLOON_FLOOR_MIB=<guest free floor>.
        args+=("-Dballoon=${PS5WL_BALLOON:-false}" "-Dballoon_floor_mib=${PS5WL_BALLOON_FLOOR_MIB:-2048}")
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
if [[ $MODE == ps5 && ${PS5WL_VIDEOOUT_ONLY:-false} != true ]]; then
    python3 "$ROOT/gpu-server/build.py" ps5 --verify "${gpud_verify_flags[@]}"
    # Packaging must prove this payload was linked against the verified
    # archive, not merely that the sysroot happens to be fresh today.
    sha256sum "$PREFIX/lib/libps5wl-gpud.a" >"$OUT/ps5wl.gpud-archive-sha256"
fi
echo "Built $OUT/ps5wl"
