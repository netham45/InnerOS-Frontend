#!/bin/sh
# pack-conformance.sh OUT.tar.gz: the in-guest conformance bundle: deqp-vk + deqp-gles2/3/31 (built on this Ubuntu 24.04 host: the stock guest's glibc/libstdc++),
# their data directories, the CTS mustpass lists (lists/), run-cts.py (python3 stdlib, resumes after crashes/hangs).  Unpacked to /home/ubuntu/cts, nothing installed.
set -eu
ROOT=/home/netham45/ps5_wayland
C=$ROOT/build/conformance
B=$C/cts-build
V=$B/external/vulkancts/modules/vulkan
M=$C/cts/external/vulkancts/mustpass/main/vk-default
G=$C/cts/external/openglcts/data/gl_cts/data/mustpass/gles/aosp_mustpass/main
T=$(mktemp -d "$ROOT/build/guest-pack.XXXXXX")
D=$T/cts
mkdir -p "$D/lists"
cp "$V/deqp-vk" "$D/"; cp -r "$V/vulkan" "$D/vulkan"
for s in gles2 gles3 gles31; do cp "$B/modules/$s/deqp-$s" "$D/"; cp -r "$B/modules/$s/$s" "$D/$s"; cp "$G/$s-main.txt" "$D/lists/$s.txt"; done
for g in api memory synchronization texture renderpasses draw compute query-pool ssbo ubo robustness; do cp "$M/$g.txt" "$D/lists/vk-$g.txt"; done
for g in image pipeline; do cat "$M/$g"/*.txt > "$D/lists/vk-$g.txt"; done
cp "$ROOT/conformance/guest/run-cts.py" "$ROOT/conformance/guest/run-all.sh" "$D/"; chmod +x "$D/run-cts.py" "$D/run-all.sh"
strip --strip-unneeded "$D"/deqp-* 2>/dev/null || true
(cd "$D/lists" && wc -l *.txt > ../lists-counts.txt)
tar -C "$T" -czf "$1" cts
rm -rf "$T"
sha256sum "$1"; ls -l "$1"
