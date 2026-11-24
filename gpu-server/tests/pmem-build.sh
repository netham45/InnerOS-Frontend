#!/bin/bash
# Host build of gpud-host-inplace for the P-MEM checks (conformance/pmem.py, tests/pmem-mutants.py): the real vtest/vrend code with the default-off counters on.
#   gpu-server/tests/pmem-build.sh NAME [SRC_ROOT]      -> build/pmem/b-NAME/gpud-host-inplace
# SRC_ROOT (default: this checkout) supplies gpu-server/, common/, compositor/ and gpu-server/core/patches; the virglrenderer source is extracted
# from the pinned archive and patched from SRC_ROOT's patch list into build/pmem/vkr-NAME, so a mutated or old tree never touches build/gpud.
# Runs on the host (not in env/run): it needs the host's libEGL/libGL development files, like the existing build/gpud/host-virgl-inplace* trees.
set -euo pipefail
name=$1
here=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
root=${2:-$here}
R=$here
B=$R/build/pmem/b-$name
V=$R/build/pmem/vkr-$name
mkdir -p "$R/build/pmem/pc"
# pkg-config stand-ins for the host's EGL/GL (the container has none; the system ones sit in the default linker path)
for n in egl:1.5 gl:1.2; do
  printf 'Name: %s\nDescription: host\nVersion: %s\nLibs: -l%s\nCflags: -I%s/build/conformance/mesa-src/include\n' "${n%%:*}" "${n##*:}" \
    "$([ "${n%%:*}" = egl ] && echo EGL || echo GL)" "$R" > "$R/build/pmem/pc/${n%%:*}.pc"
done
export PKG_CONFIG_PATH=$R/build/pmem/pc:$R/build/gpud/host-epoxy/install/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}
# the virglrenderer source, patched
patches=("$root"/gpu-server/core/patches/*.patch)
digest=$(cat "${patches[@]}" | sha256sum | cut -d' ' -f1)
if [ ! -f "$V/.pmem-patches" ] || [ "$(cat "$V/.pmem-patches")" != "$digest${PMEM_VKR_MUTATE_NEW:-}" ]; then
  rm -rf "$V"
  archive=$(python3 - "$R" <<'PY'
import json, sys
pins = {x['name']: x for x in json.load(open(sys.argv[1] + '/deps/versions.lock.json'))['dependencies']}
print(sys.argv[1] + '/.cache/deps/' + pins['virglrenderer']['archive'])
PY
)
  mkdir -p "$V.x" && tar -C "$V.x" -xf "$archive"
  mv "$V.x"/* "$V" && rmdir "$V.x"
  for p in "${patches[@]}"; do patch --batch -s -p1 -d "$V" -i "$p"; done
  # tests/pmem-mutants.py: one text edit of the patched renderer source (PMEM_VKR_MUTATE_FILE relative to the source root)
  if [ -n "${PMEM_VKR_MUTATE_FILE:-}" ]; then
    python3 - "$V/$PMEM_VKR_MUTATE_FILE" "$PMEM_VKR_MUTATE_OLD" "$PMEM_VKR_MUTATE_NEW" <<'PY'
import sys
path, old, new = sys.argv[1:4]
text = open(path).read()
if old not in text:
    sys.exit('mutation text not found in ' + path)
open(path, 'w').write(text.replace(old, new, 1))
PY
  fi
  echo "$digest${PMEM_VKR_MUTATE_NEW:-}" > "$V/.pmem-patches"
fi
# the build tree sees the shared host sysroot through a symlink (gpu-server/meson.build refers to ../build/host)
[ -e "$root/build" ] || ln -s "$R/build" "$root/build"
opts=(-Dvkr_source="$V" -Dvirgl_gl=true -Dinplace_test=true -Dinplace_app="$R/build/ps5/session-inputs" -Dlog_fwd=true -Dpmem_stats=true
      --buildtype=debug --prefix="$B/install")
if [ -f "$B/build.ninja" ]; then meson setup "$B" "$root/gpu-server" --reconfigure "${opts[@]}" >/dev/null
else meson setup "$B" "$root/gpu-server" "${opts[@]}" >/dev/null; fi
ninja -C "$B" -j"${JOBS:-12}" gpud-host-inplace >"$B/build.log" 2>&1 || { tail -20 "$B/build.log" >&2; exit 1; }
echo "$B/gpud-host-inplace"
