#!/bin/sh
# pack-piglit.sh OUT.tar.gz: the in-guest piglit bundle (quick profile tests of the groups fbo, pbo, buffers, texture, shader; test binaries built on this Ubuntu 24.04
# host = the guest's glibc, piglit libs + waffle (surfaceless EGL), the data files of tests/, run-piglit.py).  Unpacked to /home/ubuntu/piglit; nothing installed.
set -eu
ROOT=/home/netham45/ps5_wayland
C=$ROOT/build/conformance
T=$(mktemp -d "$ROOT/build/guest-pack.XXXXXX")
D=$T/piglit
mkdir -p "$D/bin" "$D/lib" "$D/lists"
sh "$ROOT/conformance/piglit_list.sh" quick > "$T/quick.tsv"
python3 - "$T/quick.tsv" "$D" "$C" <<'PY'
import os, re, shutil, sys
quick, D, C = sys.argv[1:4]
PREFIX = C + '/piglit/'
groups = [('fbo', r'framebuffer|fbo'), ('pbo', r'pixel_buffer|pbo'), ('buffers', r'buffer'), ('texture', r'texture|tex'), ('shader', r'shader|glsl')]
out = {g: [] for g, _ in groups}
bins = set()
for line in open(quick):
    name, cmd = line.rstrip('\n').split('\t', 1)
    for g, rx in groups:
        if re.search(rx, name, re.I):
            cmd = cmd.replace(PREFIX, '')
            out[g].append(f'{name}\t{cmd}\n')
            bins.add(cmd.split()[0])
            break
for g, rows in out.items():
    open(f'{D}/lists/piglit-{g}.tsv', 'w').writelines(rows)
    print(g, len(rows))
for b in sorted(bins):
    if os.path.exists(f'{C}/piglit-build/{b}'): shutil.copy2(f'{C}/piglit-build/{b}', f'{D}/{b}')
PY
cp "$C"/piglit-build/lib/libpiglitutil*.so* "$D/lib/"; cp -a "$C"/waffle-sysroot/lib/x86_64-linux-gnu/libwaffle-1.so* "$D/lib/"
(cd "$C/piglit" && find tests -type f ! -name '*.c' ! -name '*.cpp' ! -name '*.h' ! -name '*.py' ! -name '*.cl' ! -name 'CMakeLists*' | tar -cf - -T -) | tar -xf - -C "$D"
cp "$ROOT/conformance/guest/run-piglit.py" "$ROOT/conformance/guest/run-piglit-all.sh" "$D/"
strip --strip-unneeded "$D"/bin/* "$D"/lib/*.so.* 2>/dev/null || true
tar -C "$T" -czf "$1" piglit
rm -rf "$T"
sha256sum "$1"; ls -l "$1"
