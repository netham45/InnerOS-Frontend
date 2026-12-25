#!/bin/sh
# gpud-host.sh KERNEL_CHECKOUT [--sanitize]: the patched Mesa with the software driver (Zink over lavapipe), gpud's native host build on it, and
# gpud's tests.  KERNEL_CHECKOUT supplies testbed/vm/mesa-patches (lavapipe fixes the test bed uses).  TESTS (environment): only these meson tests.
# build/ci-mesa/install is reused while the patches are unchanged (the workflow caches it).
set -eu
k=$(cd "$1" && pwd) san=${2:-}
pw=$PWD m=$PWD/build/ci-mesa
# shellcheck disable=SC2046
set -- $(python3 -c "
import sys; sys.path.insert(0, 'deps')
from sources import PINS, fetch
print(fetch(PINS['mesa']), fetch(PINS['pacbrew-mesa']), PINS['mesa']['source_dir'], PINS['pacbrew-mesa']['source_dir'])")
rm -rf "$m/src" "$m/recipe"; mkdir -p "$m/unpack" "$m/recipe"
tar -xf "$1" -C "$m/unpack"; mv "$m/unpack/$3" "$m/src"; rmdir "$m/unpack"; tar -xf "$2" -C "$m/recipe"
for p in "$m/recipe/$4"/mesa/*.patch "$pw"/deps/mesa/patches/*.patch "$k"/testbed/vm/mesa-patches/*.patch; do
    patch -d "$m/src" --batch -p1 -i "$p" > /dev/null || { echo "$p does not apply" >&2; exit 1; }
done
digest=$(cat "$1" "$2" deps/mesa/patches/*.patch "$k"/testbed/vm/mesa-patches/*.patch .github/ci/gpud-host.sh | sha256sum | cut -d' ' -f1)
if [ "$(cat "$m/install/.digest" 2>/dev/null)" != "$digest" ]; then
    rm -rf "$m/build" "$m/install"
    printf "[binaries]\nllvm-config = 'llvm-config-19'\n" > "$m/native.ini"
    meson setup "$m/build" "$m/src" --native-file "$m/native.ini" --prefix="$m/install" --libdir=lib --buildtype=release -Db_ndebug=true --wrap-mode=nofallback \
        -Dc_args=-DPS5WL_PS5_SCANOUT=1 -Dcpp_args=-DPS5WL_PS5_SCANOUT=1 -Dauto_features=disabled -Dgallium-drivers=zink -Dvulkan-drivers=swrast -Dplatforms=x11 -Degl-native-platform=surfaceless -Degl=enabled -Dgbm=disabled \
        -Dglx=dri -Dopengl=true -Dgles1=disabled -Dgles2=enabled -Dllvm=enabled -Dshared-llvm=enabled -Dzlib=enabled -Dshader-cache=enabled \
        -Dexpat=disabled -Dxmlconfig=disabled -Dbuild-tests=false -Dvulkan-layers= -Dvideo-codecs= -Dlibunwind=disabled -Dzstd=disabled -Dvalgrind=disabled
    ninja -C "$m/build" install > "$m/build.log" || { grep -m10 -A5 'error:' "$m/build.log"; exit 1; }
    cp "$m/src/include/GL/mesa_glinterop.h" "$m/install/include/GL/"
    echo "$digest" > "$m/install/.digest"
fi
export PKG_CONFIG_PATH="$m/install/lib/pkgconfig" CPATH="$m/install/include" LD_LIBRARY_PATH="$m/install/lib"
export VK_DRIVER_FILES="$m/install/share/vulkan/icd.d/lvp_icd.x86_64.json"
export EGL_PLATFORM=surfaceless MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink LIBGL_ALWAYS_SOFTWARE=true
export MESA_SHADER_CACHE_DISABLE=true    # a test that wants stored shaders asks for them, in a directory of its own
# shellcheck disable=SC2086
PS5WL_BUILD_ENV=1 JOBS=$(nproc) python3 gpu-server/build.py host --virgl-gl $san
build=build/gpud/host${san:+-sanitize}
meson configure "$build" -Dvenus_driver_dir="$m/src"
if [ -n "$san" ]; then
    # not alignment: list_for_each_entry computes the "container" of a list's head, which is no such struct; not shift-base: Venus' generated masks set bit 31 with 1 << 31
    args=$(meson introspect "$build" --buildoptions | python3 -c "
import json, shlex, sys
print(shlex.join(next(o['value'] for o in json.load(sys.stdin) if o['name'] == 'c_args') + ['-fno-sanitize=alignment,shift-base']))")
    meson configure "$build" -Dc_args="$args"
    # not leaks: the tests' own stand-ins for a guest live until the process ends
    export ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:abort_on_error=1:print_summary=1
fi
TMPDIR=$(mktemp -d /tmp/gpud.XXXXXX)    # sockets: a path in the build folder is longer than one may be
export TMPDIR
# shellcheck disable=SC2086
meson test -C "$build" --print-errorlogs --timeout-multiplier 3 ${TESTS:-}
