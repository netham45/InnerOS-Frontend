#!/usr/bin/env bash
# Mesa patch 0222's host test (radv-event-wait.c), in the build environment:
#   radv-event-wait.sh SOURCE BUILD
# SOURCE: a scratch copy of the patched Mesa tree (build.py's), which gets the GPU model of radv-event-gpu.inc; BUILD: where its RADV is built, or is already.
# mesa_clc and vtn_bindgen2 (build.py tools) have to be in PATH.
set -euo pipefail
source=$(realpath "$1")
build=$(realpath -m "$2")
here=$(cd "$(dirname "$0")" && pwd)
platform=$source/src/amd/vulkan/winsys/ps5/radv_ps5_platform.c
grep -q '"radv-event-gpu.inc"' "$platform" || python3 - "$platform" <<'E'
import re, sys
text = open(sys.argv[1]).read()
at = text.index('- host model */')
model, count = re.subn(r'\nint\nradv_ps5_submit\(.*?\n}\n\nint\nradv_ps5_submit_part\(.*?\n}\n', '\n#include "radv-event-gpu.inc"\n', text[at:], count=1, flags=re.S)
assert count == 1
open(sys.argv[1], 'w').write(text[:at] + model)
E
grep -q ps5wl_radv_event_gpu_early "$source/src/vulkan/vulkan.sym" ||
    sed -i 's/^\t*ps5wl_radv_reap_retired;/&\n\t\tps5wl_radv_event_gpu_early;\n\t\tps5wl_radv_memory_by_device;/' "$source/src/vulkan/vulkan.sym"
# off the console Mesa has C11 threads of its own
sed -i 's/^#include <threads.h>/#include "c11\/threads.h"/' "$source/src/amd/vulkan/winsys/ps5/ps5_syncfd.c"
[[ -f $build/build.ninja ]] || meson setup "$build" "$source" --buildtype=debugoptimized -Dc_args="-I$here" -Dvulkan-drivers=amd -Dradv-winsys=ps5 -Dllvm=disabled \
    -Dmesa-clc=system -Dgallium-drivers= -Dplatforms= -Dopengl=false -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dgles1=disabled -Dgles2=disabled \
    -Dvideo-codecs= -Dvulkan-layers= -Dbuild-tests=false -Dvalgrind=disabled -Dlibunwind=disabled -Dzstd=disabled -Dexpat=disabled -Dxmlconfig=disabled \
    -Dshader-cache=disabled -Dzlib=disabled
ninja -C "$build" -j "${JOBS:-4}" src/amd/vulkan/libvulkan_radeon.so
"${CC:-cc}" -O1 -g -Wall -Wextra -Werror -pthread -I "$source/include" "$here/radv-event-wait.c" -o "$build/radv-event-wait" -ldl
RADV_EVENT_GPU_MS=5 "$build/radv-event-wait" "$build/src/amd/vulkan/libvulkan_radeon.so"
