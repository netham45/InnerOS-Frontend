#!/usr/bin/env bash
set -euo pipefail
export PS5WL_CI_CCACHE=1

for family in mesa-native ps5; do
    env/run bash -c 'CCACHE_DIR="$PWD/.cache/ccache/$1" ccache --zero-stats' -- "$family"
done
make deps-ps5
env/run deps/mesa/build.sh tools
env/run deps/mesa/build.sh ps5
make pulse-ps5
for family in mesa-native ps5; do
    env/run bash -c 'CCACHE_DIR="$PWD/.cache/ccache/$1" ccache --show-stats' -- "$family" > "$RUNNER_TEMP/frontend-$family.stats"
done
