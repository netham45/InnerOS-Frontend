#!/bin/sh
# Stages the inputs of the guest-session PS5 build (PS5WL_SESSION=true compositor/build.sh ps5) from the lkl-kernel tree into build/ps5/session-inputs:
#   loader/  the patched module-loader source tree (patch standalone-89-ml-lib applied: ml_lib1060.c, phase2/3, firmware_profile, kdlsym, paging, util, include/, *.inc)
#   abi/     the core's control ABI headers (core/include/lkl_*.h)
#   app/     BOOT recipe, donation library, and sealed-ABI RAMMAP implementation
# Env: LKL_TREE (default $HOME/lkl-kernel); LOADER_SRC (default $LKL_TREE/build/ps5loader-session-loop-core10/src, the tree of the payload ELF the console runs use).
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
LKL=${LKL_TREE:-$HOME/lkl-kernel}
LDR=${LOADER_SRC:-$LKL/build/ps5loader-session-loop-core10/src}
IN=$ROOT/build/ps5/session-inputs
for f in "$LDR/ml_lib1060.c" "$LDR/include/ml_lib.h" "$LKL/core/include/lkl_core_abi.h" "$LKL/ps5/app/ps5wl_boot_core.c" "$LKL/ps5/app/ps5wl_donate.c" "$LKL/ps5/app/ps5wl_rammap.c" "$LKL/ps5/app/ps5wl_rammap.h"; do
    [ -f "$f" ] || { echo "missing $f (set LKL_TREE / LOADER_SRC)" >&2; exit 2; }
done
rm -rf "$IN" && mkdir -p "$IN/loader" "$IN/abi" "$IN/app"
cp -R "$LDR"/. "$IN/loader/"
cp "$LKL"/core/include/*.h "$IN/abi/"
cp "$LKL"/ps5/app/ps5wl_boot_core.c "$LKL"/ps5/app/ps5wl_donate.c "$LKL"/ps5/app/ps5wl_donate.h "$LKL"/ps5/app/ps5wl_rammap.c "$LKL"/ps5/app/ps5wl_rammap.h "$IN/app/"
# provenance for the artifact: what the ELF was built from
( cd "$LKL" && printf 'lkl-kernel %s\nloader %s\n' "$(git rev-parse --short HEAD)" "$LDR" ) > "$IN/PROVENANCE"
find "$IN" -type f | sort | xargs sha256sum | sha256sum | cut -c1-16 > "$IN/INPUTS_ID"
echo "staged $IN ($(cat "$IN/INPUTS_ID"))"
