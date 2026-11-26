#!/usr/bin/env bash
# Usage: deps/virglrenderer/build.sh ps5|host
# ps5: stock virglrenderer 1.2.0 -> build/ps5/sysroot (needs deps/ps5/build.sh --only libepoxy first)
# host: stock virglrenderer 1.2.0 + libepoxy -> build/stock-venus/install (for host tests).
#       Runs natively with the host toolchain (the Arch container's glibc 2.44 exposes C23 call_once,
#       which collides with the stock Mesa c11 threads compat in virglrenderer 1.2.0).
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
if [[ ${1:-} == ps5 ]]; then
    if [[ ${PS5WL_BUILD_ENV:-} != 1 ]]; then exec "$root/env/run" "$0" "$@"; fi
    source "$root/toolchain/env.sh"
    "$root/cross/setup.sh"
fi
exec python3 "$root/deps/virglrenderer/build.py" "$@"
