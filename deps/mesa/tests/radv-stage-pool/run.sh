#!/usr/bin/env bash
# The stage pool's host benchmark (Mesa patch 0130).  Needs a Linux host build of this tree's RADV with Mesa's AMDGPU noop DRM shim:
#   meson setup B <patched mesa> -Dvulkan-drivers=amd -Dradv-winsys=amdgpu -Dllvm=disabled -Dgallium-drivers= -Dplatforms= -Dtools=drm-shim ... && ninja -C B
# (libdrm >= 2.4.133 for amdgpu.h; the PS5-only radv_gs_compute.c is not part of the amdgpu-winsys build, so link libvulkan_radeon.so with a stub object defining the
# radv_gs_compute_* symbols: no stage of this benchmark takes the geometry-as-compute path.)  Also needs glslangValidator, python3, a C compiler and libvulkan.
#   run.sh <mesa build dir> <scratch dir> [shader config: lights pom_steps pcf_radius wind_iters influences]
set -euo pipefail
build=$(realpath "$1")
work=$(realpath -m "$2")
cfg=${3:-"40 24 3 300 4"}
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$work"
python3 "$here/gen_shaders.py" "$work" $cfg
glslangValidator -V "$work/ue_surface.vert" -o "$work/vs.spv" >/dev/null
glslangValidator -V "$work/ue_surface.frag" -o "$work/fs.spv" >/dev/null
cc -O2 -Wall -Wextra -o "$work/bench" "$here/bench.c" -lvulkan -lpthread
export VK_DRIVER_FILES=$build/src/amd/vulkan/radeon_devenv_icd.x86_64.json AMDGPU_GPU_ID=navi10 MESA_SHADER_CACHE_DISABLE=true BENCH_SPV_DIR=$work
shim=$build/src/amd/drm-shim/libamdgpu_noop_drm_shim.so
cpus=${BENCH_CPUS:-0-12} # the console's game set is 13 logical CPUs

echo "== shaders: $cfg"
echo "== one create at a time"
for w in 0 3; do
   echo "-- PS5WL_RADV_STAGE_WORKERS=$w"
   LD_PRELOAD=$shim PS5WL_RADV_STAGE_WORKERS=$w taskset -c "$cpus" "$work/bench" seq 16 2>&1 | grep -E '^latency|^stage'
done
echo "== concurrent creates, interleaved A/B (workers 0 / 3), threads x burn"
for sc in "2 0" "3 4" "6 0"; do
   set -- $sc
   for round in 1 2; do
      for w in 0 3; do
         printf 'threads=%s burn=%s workers=%s: ' "$1" "$2" "$w"
         LD_PRELOAD=$shim PS5WL_RADV_STAGE_WORKERS=$w taskset -c "$cpus" "$work/bench" conc "$1" 6 "$2" 2>&1 | grep -E '^conc|^latency|^probe' | tr '\n' ' '
         echo
      done
   done
done
echo "== ISA of every stage must not depend on the helpers"
for w in 0 3; do
   LD_PRELOAD=$shim PS5WL_RADV_STAGE_WORKERS=$w "$work/bench" verify 12 2>/dev/null | grep verify >"$work/verify-$w.txt"
done
cmp "$work/verify-0.txt" "$work/verify-3.txt" && echo "identical ($(wc -l <"$work/verify-0.txt") variants)"
