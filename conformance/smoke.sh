#!/bin/sh
# runs inside env/run: gpud-host (Zink on lavapipe via the loader shim) + a client through the virgl vtest dialect
ROOT=$(cd "$(dirname "$0")/.." && pwd)
R=$ROOT/build/conformance/run
T=$ROOT/build/host-tests/zink
D=$ROOT/build/host/deps/libdrm
mkdir -p $T
export PATH=$ROOT/build/host/sysroot/bin:$PATH
[ -f $T/libvulkan.so.1 ] || clang -shared -fPIC -DBUILD_LOADER_SHIM $ROOT/gpu-server/tests/zink-scanout-export-host.c -o $T/libvulkan.so.1 -ldl
rm -f $R/vt $R/rd
VK_ICD_FILENAMES=$ROOT/build/mesa/host-lavapipe/sysroot/share/vulkan/icd.d/lvp_icd.x86_64.json PS5WL_GPUD_TEST_VIRGL=1 EGL_PLATFORM=surfaceless \
 MESA_LOADER_DRIVER_OVERRIDE=zink LIBGL_ALWAYS_SOFTWARE=1 \
 LD_LIBRARY_PATH=$ROOT/build/conformance/vkloader:$ROOT/build/host/sysroot/lib:$D:$ROOT/build/conformance/mesa-zink/sysroot/lib \
 ${GPUD_HOST:-$ROOT/build/gpud/host-virgl/gpud-host} $R/vt $R/rd > $R/server.log 2>&1 &
SP=$!
for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do [ -S $R/vt ] && break; sleep 0.3; done
[ -n "$PRE_PROBE" ] && { python3 -c "import socket,sys;s=socket.socket(socket.AF_UNIX);s.connect(sys.argv[1])" $R/vt; sleep 0.5; }
[ -n "$PROBE" ] && { timeout 30 $PROBE $R/vt $2; kill $SP; wait $SP 2>/dev/null; exit 0; }
EGL_PLATFORM=surfaceless LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=virpipe VTEST_GPUD_DIALECT=1 VTEST_SOCKET_NAME=$R/vt \
 LD_LIBRARY_PATH=$ROOT/build/conformance/mesa-virgl/sysroot/lib:$ROOT/build/host/sysroot/lib:$D timeout 60 "$@" 2>&1 | head -60
kill $SP 2>/dev/null; wait $SP 2>/dev/null
tail -5 $R/server.log
