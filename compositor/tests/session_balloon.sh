#!/bin/sh
# Host test of the session's balloon adapter over the real gpud arena (see session-balloon-adapter.c).
# Env: LKL_ABI = directory with the sealed core's lkl_core_abi.h (default: build/ps5/session-inputs/abi; it must carry LKL_CTL_BALLOON),
#      CC (default cc).  Mutants: python3 compositor/tests/balloon-adapter-mutants.py
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
ABI=${LKL_ABI:-$ROOT/build/ps5/session-inputs/abi}
grep -q LKL_CTL_BALLOON "$ABI/lkl_core_abi.h" || { echo "$ABI/lkl_core_abi.h has no LKL_CTL_BALLOON: set LKL_ABI to a core tree with the balloon ABI" >&2; exit 2; }
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
${CC:-cc} -std=gnu11 -O1 -g -Wall -Wextra -pthread -I"$ABI" -I"$ROOT/compositor/src" -I"$ROOT/gpu-server/dmem" \
    "$ROOT/compositor/tests/session-balloon-adapter.c" "$ROOT/compositor/src/session_ps5_balloon.c" "$ROOT/gpu-server/dmem/ps5wl_dmem.c" -o "$T/t"
"$T/t"
