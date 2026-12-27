#!/usr/bin/env bash
# Mesa patch 0223's host test (radv-heap-window.c), in the build environment:
#   radv-heap-window.sh SOURCE BUILD
# SOURCE: a scratch copy of the patched Mesa tree (build.py's); BUILD: where its RADV is built, or is already.
# mesa_clc and vtn_bindgen2 (build.py tools) have to be in PATH.
set -euo pipefail
source=$(realpath "$1")
build=$(realpath -m "$2")
here=$(cd "$(dirname "$0")" && pwd)
# off the console Mesa has C11 threads of its own
sed -i 's/^#include <threads.h>/#include "c11\/threads.h"/' "$source/src/amd/vulkan/winsys/ps5/ps5_syncfd.c"
[[ -f $build/build.ninja ]] || meson setup "$build" "$source" --buildtype=debugoptimized -Dc_args="-I$here/../../../gpu-server/core" -Dvulkan-drivers=amd -Dradv-winsys=ps5 -Dllvm=disabled \
    -Dmesa-clc=system -Dgallium-drivers= -Dplatforms= -Dopengl=false -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dgles1=disabled -Dgles2=disabled \
    -Dvideo-codecs= -Dvulkan-layers= -Dbuild-tests=false -Dvalgrind=disabled -Dlibunwind=disabled -Dzstd=disabled -Dexpat=disabled -Dxmlconfig=disabled \
    -Dshader-cache=disabled -Dzlib=disabled
ninja -C "$build" -j "${JOBS:-4}" src/amd/vulkan/libvulkan_radeon.so
"${CC:-cc}" -O1 -g -Wall -Wextra -Werror -rdynamic -I "$source/include" "$here/radv-heap-window.c" -o "$build/radv-heap-window" -ldl
"$build/radv-heap-window" "$build/src/amd/vulkan/libvulkan_radeon.so"
