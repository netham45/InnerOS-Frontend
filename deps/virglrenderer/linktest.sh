#!/usr/bin/env bash
# Link (do not run) a PS5 ELF against the installed stock virglrenderer + server objects.
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
if [[ ${PS5WL_BUILD_ENV:-} != 1 ]]; then exec "$root/env/run" "$0" "$@"; fi
source "$root/toolchain/env.sh"
mkdir -p "$root/build/ps5/linktest"
read -r -a flags <<< "$("$root/cross/pkg-config" --static --cflags --libs virglrenderer-embed)"
prospero-clang -std=gnu11 "$root/deps/virglrenderer/linktest.c" "${flags[@]}" -pthread \
    -o "$root/build/ps5/linktest/virgl-linktest.elf"
