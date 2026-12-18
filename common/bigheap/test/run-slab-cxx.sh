#!/usr/bin/env bash
# Builds and runs the C++ operator new / delete wrapper test (slab_cxx.cpp) the way the Mesa DSOs are linked: deps/mesa/ps5_alloc_dso_wrap.c with --wrap of the
# malloc family and of every new / delete form (the names are read from deps/mesa/build.py so the test cannot drift from the build).  Needs gcc, g++ and python3.
#   common/bigheap/test/run-slab-cxx.sh [build-dir] [wrapper-source]
set -euo pipefail
root=$(cd "$(dirname "$0")/../../.." && pwd)
out=${1:-$(mktemp -d)}
wrap_src=${2:-$root/deps/mesa/ps5_alloc_dso_wrap.c}
mkdir -p "$out"
names=$(python3 - "$root/deps/mesa/build.py" <<'EOF'
import re, sys
text = open(sys.argv[1]).read()
new = re.search(r"cxx_new = \[(.*?)\]", text, re.S).group(1)
dele = re.search(r"cxx_delete = \[(.*?)\]", text, re.S).group(1)
print(",".join(re.findall(r"'([^']+)'", new + dele)))
EOF
)
wraps="malloc,calloc,realloc,free,posix_memalign,aligned_alloc,memalign,malloc_usable_size,$names"
cc=${CC:-gcc}; cxx=${CXX:-g++}
inc=(-I "$root/common/bigheap")
$cc -std=gnu11 -O2 -fPIC -DPS5WL_DSO_CENSUS=0 -DPS5WL_DSO_ROUTE=1 -c "$wrap_src" -o "$out/wrap.o"
for f in ps5wl_slab ps5wl_bigheap ps5wl_heap_route; do
    $cc -std=gnu11 -O2 -fPIC "${inc[@]}" -c "$root/common/bigheap/$f.c" -o "$out/$f.o"
done
$cxx -std=c++17 -O2 -c "$root/common/bigheap/test/slab_cxx_sdk.cpp" -o "$out/sdk.o"
$cxx -std=c++17 -O2 -fsized-deallocation -pthread -static-libstdc++ -static-libgcc "${inc[@]}" "$root/common/bigheap/test/slab_cxx.cpp" "$out/sdk.o" "$out/wrap.o" \
    "$out/ps5wl_slab.o" "$out/ps5wl_bigheap.o" "$out/ps5wl_heap_route.o" -Wl,--wrap="${wraps//,/,--wrap=}" -o "$out/slab_cxx"
"$out/slab_cxx"
