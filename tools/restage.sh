#!/bin/sh
# tools/restage.sh BLOBDIR NEWSTAGE: stage a desktop installer from the current clean tree at commit $SRC_COMMIT against a sealed core blob.
# BASE_STAGE (default: the R24 stage) supplies app/, mesa/ and source.tar that are copied unchanged.
# Env: GPU_PMEM_STATS=1 builds the default-off P-MEM allocation counters (gpud pmem lines), DISPLAY_PIPE=1 the compositor's display-pipe instrumentation, ALLOC_CENSUS=1 the allocation census + vm_map entry census (compositor -Dalloc_census; pair it with VULKAN_SRC/GALLIUM_SRC from deps/mesa/build.sh ps5 --driver=radv --profile-dso-alloc, whose DSOs import the census and fail to load without it), GPU_DRAW_SECTIONS=1 times every section of a vrend draw (phase-hist draw-sections line; off for runs that judge performance), GPU_LOG_FWD=1 forwards the process's stderr (Mesa/RADV/Zink messages) into the log, GPU_RADV_DEBUG=nodcc sets RADV_DEBUG in the ps5wl process (diagnostic, default unset), ZC_TRACE=1 builds the default-off present/done/flip trace into the compositor, GPU_SUBMIT_PC_PROFILE=1 builds the stall sampler, VULKAN_SRC=path overrides libvulkan.so.1, GALLIUM_SRC=path overrides libgallium-26.2.0.so, SRC_COMMIT=<hash> is required (clean tracked tree at HEAD).
# Example: GPU_SUBMIT_PC_PROFILE=1 VULKAN_SRC=$PWD/build/mesa-r22/libvulkan.so.1 SRC_COMMIT=7fbe60b sh tools/restage.sh BLOBDIR build/NEW-stage
# Any failed step stops the script and leaves no NEWSTAGE (tools/test-restage.py): the stage is assembled in NEWSTAGE.partial and renamed only after the ABI check.
set -eu
cd "$(dirname "$0")/.."
S=$1; N=$2; P=${BASE_STAGE:-build/winevenus-r4s4r24-14n-stage}; R=$P; T=$N.partial

# Run a step with only the last LINES of its stdout shown.  A pipe into tail would hide the step's exit status (sh has no pipefail): a failed
# build then went on and staged the installer of the previous build.
step() {
	lines=$1; shift
	out=$(mktemp)
	if "$@" >"$out"; then
		tail -n "$lines" "$out"
		rm -f "$out"
	else
		rc=$?
		cat "$out" >&2
		rm -f "$out"
		echo "restage: step failed (exit $rc): $*" >&2
		exit 1
	fi
}

[ "$(git rev-parse --short=7 HEAD)" = "${SRC_COMMIT:?SRC_COMMIT is required}" ] && [ -z "$(git status --porcelain --untracked-files=no)" ] || { echo "tree is not the clean source commit $SRC_COMMIT" >&2; exit 1; }
[ -f "$S/abi-seal.json" ] && [ -f "$S/lkl-core-ps5.blob" ] || { echo "missing abi-seal.json / blob in $S" >&2; exit 1; }
rm -rf "$N" "$T"
trap 'rm -rf "$T"' EXIT
# only an installer this run builds can be staged
rm -f launcher/ps5wl-install.elf launcher/ps5wl-install-desktop.elf launcher/ps5wl-install-desktop.elf.sha256 launcher/ps5wl-install-desktop.elf.gpud-source-receipt.json launcher/ps5wl-install-desktop.elf.toolchain.json
step 1 ./env/run python3 gpu-server/build.py ps5 --host3d --phase-hist $([ "${GPU_SUBMIT_PC_PROFILE:-0}" = 1 ] && echo --submit-pc-profile) $([ "${GPU_LOG_FWD:-0}" = 1 ] && echo --log-fwd) $([ "${GPU_PMEM_STATS:-0}" = 1 ] && echo --pmem-stats) $([ "${GPU_DRAW_SECTIONS:-0}" = 1 ] && echo --draw-sections)
step 1 env PS5WL_CORE_ABI_SEAL=$S/abi-seal.json PS5WL_CORE_BLOB=$S/lkl-core-ps5.blob JOBS=12 make -C launcher ps5wl-install-desktop.elf VULKAN_LIBRARY=${VULKAN_SRC:-$PWD/$R/mesa/libvulkan.so.1} EGL_LIBRARY=$PWD/$R/mesa/libEGL.so.1.0.0 GL_LIBRARY=$PWD/$R/mesa/libGL.so.1.2.0 GALLIUM_LIBRARY=${GALLIUM_SRC:-$PWD/$R/mesa/libgallium-26.2.0.so} GPU_VIRGL=1 GPU_HOST3D=1 GPU_SUBMIT_PC_PROFILE=${GPU_SUBMIT_PC_PROFILE:-0} GPU_PHASE_HIST=1 ZC_TRACE=${ZC_TRACE:-0} GPU_RADV_DEBUG=${GPU_RADV_DEBUG:-} GPU_LOG_FWD=${GPU_LOG_FWD:-0} GPU_DRAW_SECTIONS=${GPU_DRAW_SECTIONS:-0} GPU_PMEM_STATS=${GPU_PMEM_STATS:-0} DISPLAY_PIPE=${DISPLAY_PIPE:-0} ALLOC_CENSUS=${ALLOC_CENSUS:-0} GPU_TEST_ROOT=1 GPU_TEST_ROOT_IMAGE=/data/lkl/gputest3-root.img SSH_FORWARD=1 SCRIPTED_INPUT=1 MESA_CACHE_STATS=1 INPUT_CORRELATION=0 POWER_TRACE=1 FLIP_TIMING=1 DESKTOP_DONATE_MIB=8192 DESKTOP_BOOT_MIB=8000
mkdir -p $T/launcher $T/compositor; cp -a $P/app $P/mesa $P/source.tar $T/
[ -z "${VULKAN_SRC:-}" ] || cp "$VULKAN_SRC" $T/mesa/libvulkan.so.1
[ -z "${GALLIUM_SRC:-}" ] || cp "$GALLIUM_SRC" $T/mesa/libgallium-26.2.0.so
cp build/ps5/compositor-session/ps5wl $T/compositor/ps5wl
cp launcher/ps5wl-install.elf launcher/ps5wl-install-desktop.elf.sha256 launcher/ps5wl-install-desktop.elf.gpud-source-receipt.json launcher/ps5wl-install-desktop.elf.toolchain.json $T/launcher/
step 2 python3 compositor/tools/stage-core-abi.py $S/abi-seal.json $S/lkl-core-ps5.blob $T/abi
step 1 python3 compositor/tools/stage-core-abi.py --verify-staged $T/abi $(sha256sum $S/lkl-core-ps5.blob | cut -d' ' -f1)
(cd $T && sha256sum launcher/ps5wl-install.elf compositor/ps5wl source.tar mesa/libgallium-26.2.0.so mesa/libvulkan.so.1 > SHA256SUMS; cat SHA256SUMS)
mv $T $N
step 1 ./env/run python3 gpu-server/build.py ps5 --host3d
