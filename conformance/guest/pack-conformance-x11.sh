#!/bin/sh
# pack-conformance-x11.sh OUT.tar.gz: the add-on for the window-surface pass: deqp-gles{2,3,31}-x11 (DEQP_TARGET=x11_egl build in build/conformance/cts-build-x11) + run-all-window.sh
# + the current run-cts.py; unpacks over /home/ubuntu/cts (the main bundle must be there for lists/ and the data dirs).
set -eu
ROOT=/home/netham45/ps5_wayland
B=$ROOT/build/conformance/cts-build-x11
T=$(mktemp -d "$ROOT/build/guest-pack.XXXXXX")
D=$T/cts
mkdir -p "$D"
for s in gles2 gles3 gles31; do cp "$B/modules/$s/deqp-$s" "$D/deqp-$s-x11"; done
cp "$ROOT/conformance/guest/run-cts.py" "$ROOT/conformance/guest/run-all-window.sh" "$D/"
chmod +x "$D"/run-cts.py "$D"/run-all-window.sh
strip --strip-unneeded "$D"/deqp-* 2>/dev/null || true
tar -C "$T" -czf "$1" cts
rm -rf "$T"
sha256sum "$1"; ls -l "$1"
