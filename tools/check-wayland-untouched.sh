#!/bin/sh
# Fails when a Wayland-related path differs from its base (6189d88).
cd "$(dirname "$0")/.." || exit 2
BASE=6189d88
git diff --exit-code --stat "$BASE" -- compositor/src/backend/ps5/zc_scanout.c compositor/src/backend/ps5/zc_scanout.h compositor/src/backend/ps5/ps5-zc-scanout.xml compositor/src/backend/ps5/zc_desc.h deps/ps5/patches/wlroots deps/ps5/patches/libwayland || { echo "check-wayland-untouched: FAIL (differs from $BASE)"; exit 1; }
echo "check-wayland-untouched: OK (empty diff vs $BASE)"
