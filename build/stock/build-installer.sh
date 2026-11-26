#!/bin/bash
# One-command installer build. Env: STOP_AFTER=N (run steps 1..N only; default 6), LKL_R51 (r51 dir).
set -euo pipefail
ROOT=$(cd -- "$(dirname -- "$0")/../.." && pwd); cd "$ROOT"
R51=${LKL_R51:-$HOME/lkl-kernel/build/ps5core-r51-final}
WANT=b5cae36abec4cf99080f98793e2084b9295469648c27b57a7e4170426711a066
STOP=${STOP_AFTER:-6}
# env/run mounts only the worktree; .sdk is a symlink out of it. Shim podman to also mount the .sdk/.cache/mesa-sources/mesa-tools symlink targets.
SDK=$(readlink -f "$ROOT/.sdk"); CACHE=$(readlink -f "$ROOT/.cache")
MSRC=$(readlink -f "$ROOT/build/mesa/sources/sources"); MTOOLS=$(readlink -f "$ROOT/build/mesa/tools"); HSYS=$(readlink -f "$ROOT/build/host/sysroot")
mkdir -p /tmp/pshim
cat > /tmp/pshim/podman <<SH
#!/bin/bash
if [ "\${1:-}" = run ]; then shift; exec /usr/bin/podman run --volume $SDK:$SDK:ro --volume $CACHE:$CACHE --volume $MSRC:$MSRC --volume $MTOOLS:$MTOOLS --volume $HSYS:$HSYS:ro --volume $HOME/ps5_wayland/build/ps5/pulseaudio:$HOME/ps5_wayland/build/ps5/pulseaudio:ro --volume $HOME/ps5_wayland/build/ps5/pulse-deps:$HOME/ps5_wayland/build/ps5/pulse-deps:ro --volume $HOME/ps5_wayland/build/ps5/pulse-stage:$HOME/ps5_wayland/build/ps5/pulse-stage:ro --volume $HOME/ps5_wayland/build/ps5/pulseaudio-stage:$HOME/ps5_wayland/build/ps5/pulseaudio-stage:ro --volume $HOME/ps5_wayland/build/ps5/clients:$HOME/ps5_wayland/build/ps5/clients:ro "\$@"; fi
exec /usr/bin/podman "\$@"
SH
chmod +x /tmp/pshim/podman
export PATH=/tmp/pshim:$PATH

echo "== 1: verify r51 blob and stage sealed ABI into build/ps5/session-inputs/abi"
sha=$(sha256sum "$R51/lkl-core-ps5.blob" | cut -d' ' -f1)
[[ $sha == "$WANT" ]] || { echo "blob sha $sha != $WANT" >&2; exit 1; }
python3 compositor/tools/stage-core-abi.py "$R51/abi-seal.json" "$R51/lkl-core-ps5.blob" "$ROOT/build/ps5/session-inputs/abi" | tail -2
echo "blob sha256 $WANT OK"
export PS5WL_CORE_ABI_SEAL=$R51/abi-seal.json PS5WL_CORE_BLOB=$R51/lkl-core-ps5.blob
[[ $STOP -ge 2 ]] || exit 0

echo "== 2: PS5 Mesa"
deps/mesa/build.sh ps5
MESA_EMBED=()
if [[ ${ALLOC_CENSUS:-false} == true ]]; then
  # census Mesa DSOs (allocation events into the census compositor), embedded instead of the production ones
  deps/mesa/build.sh ps5 --profile-dso-alloc
  C=$ROOT/build/mesa/ps5-alloc-site/sysroot/lib
  MESA_EMBED=(VULKAN_LIBRARY=$C/libvulkan.so.1 GALLIUM_LIBRARY=$C/libgallium-26.2.0.so EGL_LIBRARY=$C/libEGL.so.1.0.0 GL_LIBRARY=$C/libGL.so.1.2.0)
fi
L=build/ps5/sysroot/lib
for f in libvulkan.so.1 libgallium-26.2.0.so libEGL.so.1.0.0 libGL.so.1.2.0; do sha256sum "$L/$f"; done
[[ $STOP -ge 3 ]] || exit 0

echo "== 3: gpud (HOST3D: persistent/coherent GL buffers, needed for GL 4.5) and session compositor"
env/run python3 gpu-server/build.py ps5 --host3d ${GPUD_LOG_FWD:+--log-fwd}
PS5WL_GPUD_HOST3D=1 PS5WL_GPUD_LOG_FWD=${GPUD_LOG_FWD:-0} PS5WL_ALLOC_CENSUS=${ALLOC_CENSUS:-false} PS5WL_SESSION=true compositor/build.sh ps5
[[ $STOP -ge 4 ]] || exit 0

echo "== 4: launcher ps5wl-install-desktop.elf"
make -C launcher ps5wl-install-desktop.elf "${MESA_EMBED[@]}" ALLOC_CENSUS=$( [ "${ALLOC_CENSUS:-false}" = true ] && echo 1 || echo 0 ) GPU_LOG_FWD=${GPUD_LOG_FWD:-0} GPU_TEST_ROOT=1 GPU_TEST_ROOT_IMAGE=/data/lkl/gputest3-root.img
[[ $STOP -ge 5 ]] || exit 0

echo "== 5: embedded payloads"
python3 - launcher/ps5wl-install-desktop.elf <<'PY'
import hashlib, sys
d = open(sys.argv[1], 'rb').read()
for n, p in [('compositor', 'build/ps5/compositor-session/ps5wl'),
             ('libvulkan', 'build/ps5/sysroot/lib/libvulkan.so.1'),
             ('libgallium', 'build/ps5/sysroot/lib/libgallium-26.2.0.so'),
             ('libEGL', 'build/ps5/sysroot/lib/libEGL.so.1.0.0'),
             ('libGL', 'build/ps5/sysroot/lib/libGL.so.1.2.0')]:
    b = open(p, 'rb').read()
    print(n, hashlib.sha256(b).hexdigest()[:8], len(b), 'B offset', d.find(b))
PY
echo "== 6: installer"
sha256sum launcher/ps5wl-install-desktop.elf; stat -c '%s B' launcher/ps5wl-install-desktop.elf
