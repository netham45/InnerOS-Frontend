#!/usr/bin/env bash
# Usage: build-ps5.sh base|mesa
#   base: pinned host/PS5 dependencies and PulseAudio (no Mesa outputs).
#   mesa: Mesa native tools and PS5 RADV, on top of the base outputs.
set -euo pipefail
export PS5WL_CI_CCACHE=1

zero_stats() {
    for family in mesa-native ps5; do
        env/run bash -c 'CCACHE_DIR="$PWD/.cache/ccache/$1" ccache --zero-stats' -- "$family"
    done
}

case "${1:?phase}" in
    base)
        zero_stats
        make deps-ps5
        make pulse-ps5
        ;;
    mesa)
        # The base phase zeroed the counters when it ran; otherwise start here.
        [[ ${FRONTEND_BASE_MISS:-} == 1 ]] || zero_stats
        # A restored base snapshot may carry headers from an older Mesa patch set.
        env/run deps/mesa/build.sh headers-ps5
        env/run deps/mesa/build.sh tools
        env/run deps/mesa/build.sh ps5
        for family in mesa-native ps5; do
            env/run bash -c 'CCACHE_DIR="$PWD/.cache/ccache/$1" ccache --show-stats' -- "$family" > "$RUNNER_TEMP/frontend-$family.stats"
        done
        ;;
    *) exit 2 ;;
esac
