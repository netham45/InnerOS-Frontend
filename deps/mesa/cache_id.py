#!/usr/bin/env python3
"""The id of RADV's shader cache: it changes when compiled output can change, and only then.

RADV's pipeline cache (and the disk cache under it) keys every entry by the pipeline, the shader's SPIR-V, the pipeline state, and the device's compiler
inputs (device->cache_hash: ac_compiler_info, the compiler's hw values and its key bits, all read at run time from the winsys and the instance), and by
the driver's cache id, -Dradv-build-id: a build with another id finds none of the old entries. The id was a hash of the Mesa tarball and of every patch
byte, so every build of the console frontend started with an empty cache, and the first launch of each game compiled its whole set again. The run-time
inputs are already in the key; what the id has to cover is the CODE that turns (SPIR-V, state, compiler inputs) into a shader binary, and the flags it was
built with.

The id is a hash of:
  - the build flags that reach the compiler (the caller passes them: meson options, C flags, toolchain);
  - every non-C file under the compiler's source roots (generator scripts, XML registries, .cl shader sources, build files: the generated headers and the
    builtin shaders come from them);
  - every C and C++ source under the roots, except the ones in DENIED, and every file the textual #include closure of those reaches.
DENIED holds the translation units that submit, wait, allocate and talk to the console and that no shader binary passes through: the PS5 winsys, the queue and
the command buffer. Their headers count when a hashed file includes them (the closure), so a change to a header a compile file sees changes the id. The
winsys fills the run-time compiler inputs (the radeon_info subset in ac_compiler_info, hw.address_prt_wa_control_bit, ...): a change there that changes a
shader changes the key of every pipeline, so the old entries are not found, whatever the id.

Run as a script to print the id of a source tree: cache_id.py SRC [FLAG...].
"""
import hashlib
import json
import os
import re
import sys
from pathlib import Path

# Directories whose files can reach a shader binary: the NIR and SPIR-V front end, the AMD common code, ACO and the RADV driver, the Vulkan runtime that
# hashes shader stages and (de)serialises cache objects, the geometry-shader-as-compute lowering (src/poly), the utilities they use, the public headers.
ROOTS = ('include', 'src/amd', 'src/c11', 'src/compiler', 'src/gallium/include', 'src/poly', 'src/util', 'src/vulkan')
# What a build reads outside ROOTS and no shader binary depends on (the test fails on anything else): the Wayland WSI loader, the git hash and Windows
# module definition generators.
OUTSIDE_OK = ('src/loader/', 'bin/')

# Translation units that cannot change a shader binary (the files of ROOTS this applies to are those under the prefixes, or named).
DENIED_PREFIXES = ('src/amd/vulkan/winsys/',)
DENIED_FILES = ('src/amd/vulkan/radv_queue.c', 'src/amd/vulkan/radv_cmd_buffer.c',
                # the disk cache stores and returns the bytes it is given, whole or not at all (per-entry CRC)
                'src/util/disk_cache.c', 'src/util/disk_cache_os.c', 'src/util/mesa_cache_db.c', 'src/util/mesa_cache_db_multipart.c',
                'src/util/fossilize_db.c')

# Directories of generator inputs whose headers are data (read by a script, never #included): hashed whatever their suffix.
DATA_PREFIXES = ('src/amd/packets/',)

# Winsys headers that hold only memory management and diagnostics: the allocation API and the balloon (radv_ps5_platform.h, ps5_balloon_heap.h,
# radv_ps5_heap_budget.h), the profiling and counter hooks (radv_ps5_pf.h, radv_ps5_metrics.h).  A compile file may include one (through radv_ps5_winsys.h, or the
# profiler's hook in radv_shader.c) but no shader binary depends on a byte of them: the hardware values that change a shader come from the winsys's C files at run
# time (ac_compiler_info, in the cache key) and from the headers that stay hashed (radv_ps5_winsys.h, radv_ps5_drirc.h, radv_ps5_gs_heap.h).  They were hashed
# through the include closure, so every balloon / heap-budget patch (0108, 0118, 0120, 0121, 0126: a field, a macro, a declaration in radv_ps5_platform.h or
# ps5_balloon_heap.h) changed the id and every release of those emptied the console's shader cache: the next launch of each game compiled its whole set again.
NEUTRAL_HEADERS = ('src/amd/vulkan/winsys/ps5/radv_ps5_platform.h', 'src/amd/vulkan/winsys/ps5/ps5_balloon_heap.h',
                   'src/amd/vulkan/winsys/ps5/radv_ps5_heap_budget.h', 'src/amd/vulkan/winsys/ps5/radv_ps5_pf.h',
                   'src/amd/vulkan/winsys/ps5/radv_ps5_metrics.h')

SOURCE_SUFFIXES = ('.c', '.cc', '.cpp', '.cxx')
HEADER_SUFFIXES = ('.h', '.hpp', '.hh', '.inl', '.inc')
# Files that are neither compiled nor read by one that is: documentation and tests.
IGNORED_PARTS = ('/tests/', '/test/', '/docs/')
# '.sym' is the linker's export list (vulkan_ps5.sym): which symbols the driver library exports, not a byte of a shader.
IGNORED_SUFFIXES = ('.md', '.rst', '.txt', '.orig', '.rej', '.pyc', '.sym')

INCLUDE = re.compile(rb'^[ \t]*#[ \t]*(?:include|include_next|import)[ \t]*([<"])([^>"\n]+)[>"]|^[ \t]*#[ \t]*include[ \t]+([A-Za-z_]\w*)', re.M)


def _walk(src):
    files = {}
    for root in ROOTS:
        base = src / root
        if not base.is_dir():
            continue
        for directory, directories, names in os.walk(base):
            directories.sort()
            for name in names:
                path = Path(directory) / name
                rel = path.relative_to(src).as_posix()
                if name.endswith(IGNORED_SUFFIXES) or any(part in '/' + rel for part in IGNORED_PARTS) or rel in NEUTRAL_HEADERS:
                    continue
                if path.is_symlink() or not path.is_file():
                    continue
                files[rel] = path
    return files


def denied(rel):
    return rel in DENIED_FILES or rel.startswith(DENIED_PREFIXES)


def closure(src, files):
    """The textual #include closure, from every hashed C/C++ source, over the files of ROOTS: a superset of what any compiler configuration reads (an include
    inside a disabled #if counts, and an include name that matches several files counts all of them)."""
    by_suffix = {}
    for rel in files:
        parts = rel.split('/')
        for i in range(len(parts)):
            by_suffix.setdefault('/'.join(parts[i:]), []).append(rel)
    # Every file that is hashed is read for includes: the C and C++ units, and the shader sources (.cl, .comp) and generator scripts, whose output the
    # build compiles with headers of its own.
    reached = set()
    todo = [rel for rel in files if not denied(rel) and not rel.endswith(HEADER_SUFFIXES)]
    reached.update(todo)
    unresolved_macro = []
    while todo:
        rel = todo.pop()
        text = files[rel].read_bytes()
        if b'#' not in text:
            continue
        for match in INCLUDE.finditer(text):
            if match.group(3):
                unresolved_macro.append((rel, match.group(3).decode()))
                continue
            name = match.group(2).decode()
            for candidate in by_suffix.get(name, ()):
                if candidate not in reached and not (denied(candidate) and candidate.endswith(SOURCE_SUFFIXES)):
                    reached.add(candidate)
                    todo.append(candidate)
    return reached, unresolved_macro


def hashed_files(src):
    src = Path(src)
    files = _walk(src)
    reached, macros = closure(src, files)
    if macros:
        raise SystemExit('cache id: an #include of a macro in %s cannot be followed' % ', '.join('%s:%s' % m for m in macros[:5]))
    chosen = {}
    for rel, path in files.items():
        if denied(rel):
            # winsys headers count only when the closure reaches them
            if rel in reached:
                chosen[rel] = path
            continue
        if rel.endswith(SOURCE_SUFFIXES + HEADER_SUFFIXES) and not rel.startswith(DATA_PREFIXES):
            if rel in reached:
                chosen[rel] = path
        else:
            chosen[rel] = path
    return chosen


def cache_id(src, flags=()):
    """The id: 40 hex digits. flags: strings that reach the compiler, in any order."""
    digest = hashlib.sha256()
    digest.update(json.dumps(sorted(flags)).encode() + b'\0')
    for rel, path in sorted(hashed_files(src).items()):
        digest.update(rel.encode() + b'\0')
        digest.update(hashlib.sha256(path.read_bytes()).digest())
    return digest.hexdigest()[:40]


if __name__ == '__main__':
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    print(cache_id(sys.argv[1], sys.argv[2:]))
