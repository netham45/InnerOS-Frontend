#!/bin/sh
# pack.sh OUT.tar.gz CASELIST: the guest CTS package: deqp-vk (built on this Ubuntu 24.04 host, same glibc/libstdc++ as the stock guest),
# its vulkan/ data directory, run-cts.py and the case list.  Unpacked to /home/ubuntu/cts it needs nothing installed or configured.
set -eu
ROOT=/home/netham45/ps5_wayland
V=$ROOT/build/conformance/cts-build/external/vulkancts/modules/vulkan
T=$(mktemp -d "$ROOT/build/guest-pack.XXXXXX")
mkdir -p "$T/cts"
cp "$V/deqp-vk" "$T/cts/deqp-vk"
cp -r "$V/vulkan" "$T/cts/vulkan"
cp "$ROOT/conformance/guest/run-cts.py" "$T/cts/run-cts.py"
cp "$2" "$T/cts/sparse-console.txt"
strip --strip-unneeded "$T/cts/deqp-vk" 2>/dev/null || true
tar -C "$T" -czf "$1" cts
rm -rf "$T"
sha256sum "$1"
ls -l "$1"
