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

gl_cache_id (below) is the same for OpenGL, through Zink.

Run as a script to print both ids of a source tree: cache_id.py SRC [FLAG...].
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

# Winsys headers that hold only memory management and diagnostics: the allocation API (radv_ps5_platform.h), the profiling and
# counter hooks (radv_ps5_pf.h, radv_ps5_metrics.h).  A compile file may include one (through radv_ps5_winsys.h, or the profiler's hook in radv_shader.c) but no
# shader binary depends on a byte of them: the hardware values that change a shader come from the winsys's C files at run time (ac_compiler_info, in the cache
# key) and from the headers that stay hashed (radv_ps5_winsys.h, radv_ps5_drirc.h, radv_ps5_gs_heap.h).  Hashed through the include closure, every memory patch
# (a field, a macro, a declaration in radv_ps5_platform.h) changed the id and every release of those emptied the console's shader cache: the next launch of each
# game compiled its whole set again.
NEUTRAL_HEADERS = ('src/amd/vulkan/winsys/ps5/radv_ps5_platform.h',
                   'src/amd/vulkan/winsys/ps5/radv_ps5_pf.h', 'src/amd/vulkan/winsys/ps5/radv_ps5_metrics.h')

# Files that make the same shader binaries as a released version of them, or keep the ones they make otherwise from being found under an old key: the file's sha256 -> that
# of the released one, which counts instead.  Any further change of such a file changes the id again.
SAME_SHADERS = {
    # 0224: only the copy that a pipeline library keeps of its embedded samplers
    'b75ec29c30423ea205a8c479621ab67ad8abf18d5bbc8c6e44d0c9cc25f0588c': 'b75d9eb01d5694c27761eeddd67b05f172336e17a6ce17b9b87c0b4ab4c97401',   # src/amd/vulkan/radv_pipeline.c
    # 0225: another key for shaders with embedded samplers, whose stored ones may be wrong
    'f7064c332d5531a42889c7a758a52a623641dbef34fe0c6e6b97e0d488e52eb5': 'e9b3603fa21f08fb53e67405432586212935f8817fbc1accd56d45293f1713f9',   # src/vulkan/runtime/vk_nir_lower_descriptor_heaps.c
}

SOURCE_SUFFIXES = ('.c', '.cc', '.cpp', '.cxx')
HEADER_SUFFIXES = ('.h', '.hpp', '.hh', '.inl', '.inc')
# Files that are neither compiled nor read by one that is: documentation and tests.
IGNORED_PARTS = ('/tests/', '/test/', '/docs/')
# '.sym' is the linker's export list (vulkan_ps5.sym): which symbols the driver library exports, not a byte of a shader.
IGNORED_SUFFIXES = ('.md', '.rst', '.txt', '.orig', '.rej', '.pyc', '.sym')

INCLUDE = re.compile(rb'^[ \t]*#[ \t]*(?:include|include_next|import)[ \t]*([<"])([^>"\n]+)[>"]|^[ \t]*#[ \t]*include[ \t]+([A-Za-z_]\w*)', re.M)


def _walk(src, roots):
    files = {}
    for root in roots:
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


def closure(files, denied):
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


def hashed_files(src, roots=ROOTS, denied=denied):
    files = _walk(Path(src), roots)
    reached, macros = closure(files, denied)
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
        content = hashlib.sha256(path.read_bytes()).hexdigest()
        digest.update(bytes.fromhex(SAME_SHADERS.get(content, content)))
    return digest.hexdigest()[:40]


# ---- the GL side: Zink's cache id (-Dzink-build-id, patch 0216) ----
#
# The id of Zink's disk cache is also what a GL program binary is checked against (glProgramBinary), and vrend keeps every guest program as one.  It was the build id of libgallium, so any patch of Zink
# or of the GL state tracker emptied both, and KWin's first frame waited for its programs to be compiled again.  The entries hold two things:
#   - linked GL programs: NIR and link data as the GLSL compiler, NIR, the state tracker and zink_shader_finalize leave them;
#   - VkPipelineCache blobs, looked up by a hash of the NIR.  What is in one is looked up again by RADV, by SPIR-V and state, and has RADV's id: code of Zink that makes other SPIR-V finds nothing there.
# RADV's id is hashed into Zink's at run time (pipelineCacheUUID), with the driconf values.  So this id covers the first kind: the code from GLSL to finalized NIR, and what tells that code
# about the device (the caps and the NIR options Zink reports).

GL_ROOTS = ('include', 'src/c11', 'src/compiler', 'src/gallium/auxiliary', 'src/gallium/include', 'src/mesa', 'src/util')
# C files no linked program passes through: the GL entry points, Gallium's helpers other than its NIR code and the default caps, the state tracker's drawing, copies and interop, the disk cache.
GL_DENIED_PREFIXES = ('src/gallium/auxiliary/', 'src/mesa/glapi/', 'src/mesa/state_tracker/st_cb_', 'src/mesa/state_tracker/st_draw', 'src/mesa/state_tracker/st_interop')
GL_ALLOWED = ('src/gallium/auxiliary/nir/', 'src/gallium/auxiliary/util/u_screen.c')
# ... and the GL objects that hold memory. Their headers declare calls on those objects: they do not count either.
GL_OBJECTS = tuple('src/mesa/main/' + name for name in (
    'bufferobj', 'copyimage', 'externalobjects', 'fbobject', 'framebuffer', 'queryobj', 'readpix', 'renderbuffer', 'syncobj', 'texgetimage', 'teximage', 'texobj', 'texstore', 'textureview'))
GL_DENIED_FILES = tuple(f for f in DENIED_FILES if f.startswith('src/util/')) + tuple(name + '.c' for name in GL_OBJECTS)
GL_NEUTRAL_HEADERS = tuple(name + '.h' for name in GL_OBJECTS)

ZINK = 'src/gallium/drivers/zink/'
# Files that hold a little of that code among much that is not: only these functions count, with every function, table, enum and macro of the file (and, for Zink, of its other files) they reach.
GL_SLICES = {
    'src/mesa/main/context.c': ('_mesa_initialize_context',),
    'src/mesa/state_tracker/st_context.c': ('st_create_context',),
    ZINK + 'zink_compiler.c': ('zink_screen_init_compiler', 'zink_shader_finalize'),
    ZINK + 'zink_screen.c': ('init_driver_workarounds', 'zink_init_shader_caps', 'zink_init_compute_caps', 'zink_init_screen_caps'),
}
# Reached by address only, and they compile nothing: the GPU server's call that drops deleted textures (patch 0206).
GL_SLICE_STOPS = ('st_trim_current',)
# The generators of code the slices use: which device features Zink sees, and its NIR rules.
GL_FILES = (ZINK + 'zink_device_info.py', ZINK + 'nir_to_spirv/zink_nir_algebraic.py')

# Sources that were released when the id was still libgallium's build id: content -> that build id.  The same content keeps the name its entries already have on the consoles.
GL_RELEASED = {
    '8b4a6c9e9ee0ab254e4a997343a93d4d32c34b09': '392fa2bb969304bd2cc7cbfe1ef9a027a603aaed',   # v0.1.67-pf354 to pf359, in the flags of the release workflow
}

TOKEN = re.compile(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|^[ \t]*#(?:\\\n|[^\n])*|[A-Za-z_]\w*|[][{}();=]', re.S | re.M)
WORD = re.compile(r'[A-Za-z_]\w*')


class Item:
    """One top-level definition of a C file: its text and the identifiers in it (not those in comments and strings)."""

    def __init__(self, text, words, static):
        self.text, self.words, self.static = text, words, static


def definitions(rel, text):
    """{name: [Item]} of the functions, tables, enums and macros a C file defines.  Struct types are left out: what is stored in an entry has its layout from the hashed roots.  A file whose
    braces do not close is an error, not a guess."""
    found = {}
    start, words, depth, brackets, conditionals = None, set(), 0, 0, []
    called = last = value = None        # the name before the last '(' outside all brackets, the last name there, the name before '='
    body = first = None                 # the item has a '{' of its own; its first words

    def add(names, item):
        for name in names:
            found.setdefault(name, []).append(item)

    def reset():
        nonlocal start, words, called, last, value, body, first
        start, words, called, last, value, body, first = None, set(), None, None, None, False, []

    def finish(end):
        kinds = [w for w in first if w not in ('static', 'const', 'typedef', 'extern', 'inline')]
        item = Item(text[start:end], words, 'static' in first)
        if value:
            add([value], item)
        elif body and called:
            add([called], item)
        elif body and kinds and kinds[0] == 'enum':
            add(words, item)
        reset()

    reset()
    for match in TOKEN.finditer(text):
        token = match.group()
        if token.startswith(('/*', '//')):
            continue
        if token.lstrip().startswith('#'):
            directive = re.match(r'\s*#\s*(\w*)\s*(\w*)', token)
            kind = directive.group(1)
            if kind == 'define':
                item = Item(token, set(WORD.findall(token)) - {'define'}, True)
                add([directive.group(2)], item)
            elif kind in ('if', 'ifdef', 'ifndef'):
                conditionals.append((depth, brackets))
            elif kind in ('else', 'elif') and conditionals:
                depth, brackets = conditionals[-1]      # the branches of an #if open the same braces
            elif kind == 'endif' and conditionals:
                conditionals.pop()
            if start is not None:
                words.update(WORD.findall(token))
            continue
        if token[0] in '"\'':
            continue
        if start is None:
            if token in ';}':
                continue        # the end of an extern "C" block
            start = match.start()
        if token == '{':
            if depth == 0 and brackets == 0 and first == ['extern'] and not called:
                reset()
                continue
            if depth == 0:
                body = True
            depth += 1
        elif token == '}':
            depth -= 1
            if depth < 0:
                raise SystemExit('cache id: %s: a brace closes nothing' % rel)
            if depth == 0 and called and not value:
                finish(match.end())
        elif token in '([':
            if depth == 0 and brackets == 0 and token == '(' and not value and last != '__attribute__':
                called = last
            brackets += 1
        elif token in ')]':
            brackets -= 1
        elif token == ';':
            if depth == 0 and brackets == 0:
                finish(match.end())
        elif token == '=':
            if depth == 0 and brackets == 0 and not value:
                value = last
        else:
            words.add(token)
            if depth == 0 and brackets == 0:
                last = token
                if len(first) < 4:
                    first.append(token)
    if depth or brackets:
        raise SystemExit('cache id: %s: a brace is not closed' % rel)
    return found


def slices(src):
    """{file: text} of GL_SLICES: the definitions the named functions reach."""
    src = Path(src)
    zink = {p.relative_to(src).as_posix(): definitions(p.name, p.read_text()) for p in sorted((src / ZINK).glob('*.[ch]'))}
    result = {}
    for rel, roots in GL_SLICES.items():
        own = zink.get(rel) or definitions(rel, (src / rel).read_text())
        others = [(name.endswith('.h'), defs) for name, defs in zink.items() if name != rel] if rel.startswith(ZINK) else []
        reached, todo = {}, list(roots)
        for root in roots:
            if root not in own:
                raise SystemExit('cache id: %s has no function %s' % (rel, root))
        while todo:
            name = todo.pop()
            if name in reached or name in GL_SLICE_STOPS:
                continue
            items = own.get(name)
            if items is None:
                items = [item for header, defs in others for item in defs.get(name, ()) if header or not item.static]
            reached[name] = items
            for item in items:
                todo.extend(item.words)
        result[rel] = '\n'.join('%s\n%s' % (name, item.text) for name in sorted(reached) for item in reached[name])
    return result


def gl_denied(rel):
    return rel in GL_DENIED_FILES or (rel.startswith(GL_DENIED_PREFIXES) and not rel.startswith(GL_ALLOWED))


def gl_content(src, flags=()):
    """A hash of what a linked GL program depends on, 40 hex digits."""
    src = Path(src)
    parts = {rel: path.read_bytes() for rel, path in hashed_files(src, GL_ROOTS, gl_denied).items() if rel not in GL_SLICES and rel not in GL_NEUTRAL_HEADERS}
    parts.update((rel, (src / rel).read_bytes()) for rel in GL_FILES)
    parts.update((rel, text.encode()) for rel, text in slices(src).items())
    digest = hashlib.sha256(json.dumps(sorted(flags)).encode() + b'\0')
    for rel in sorted(parts):
        digest.update(rel.encode() + b'\0' + hashlib.sha256(parts[rel]).digest())
    return digest.hexdigest()[:40]


def gl_cache_id(src, flags=()):
    content = gl_content(src, flags)
    return GL_RELEASED.get(content, content)


if __name__ == '__main__':
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    print(cache_id(sys.argv[1], sys.argv[2:]), gl_content(sys.argv[1], sys.argv[2:]))
