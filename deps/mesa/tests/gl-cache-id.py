#!/usr/bin/env python3
"""Host test of the OpenGL side of deps/mesa/cache_id.py: the id of Zink's shader cache and of the GL program binaries.

  gl-cache-id.py              the rules, on a small tree
  gl-cache-id.py --src SRC    also on a patched Mesa: edits of the real files that change what a program is linked to change the id, edits like those of our patches do not
"""
import argparse
import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import cache_id as cid

Z = cid.ZINK
FILES = {
    'include/GL/gl.h': '/* api */\n',
    'src/util/macros.h': '#define M 1\n',
    'src/util/disk_cache.c': '#include "util/macros.h"\n',
    'src/compiler/glsl/linker.cpp': '#include "util/macros.h"\n#include "main/mtypes.h"\n',
    'src/compiler/nir/nir_opcodes.py': 'x = 1\n',
    'src/gallium/auxiliary/nir/tgsi_to_nir.c': '\n',
    'src/gallium/auxiliary/util/u_screen.c': '\n',
    'src/gallium/auxiliary/hud/hud_context.c': '\n',
    'src/mesa/main/mtypes.h': 'struct gl_program { int a; };\n',
    'src/mesa/main/context.c': 'static void\nfree_it(int a)\n{\n}\nint\n_mesa_initialize_context(void)\n{\n   return 1;\n}\nvoid\n_mesa_flush(void)\n{\n}\n',
    'src/mesa/state_tracker/st_glsl_to_nir.cpp': '#include "main/mtypes.h"\n#include "main/bufferobj.h"\n',
    'src/mesa/main/bufferobj.c': '#include "bufferobj.h"\n',
    'src/mesa/main/bufferobj.h': '\n',
    'src/mesa/state_tracker/st_cb_texture.c': '#include "st_cb_texture.h"\n',
    'src/mesa/state_tracker/st_cb_texture.h': '\n',
    'src/mesa/state_tracker/st_context.c': 'static void\nst_trim_current(void)\n{\n}\nstatic void\nst_init(void)\n{\n   hook(st_trim_current);\n}\n'
                                           'struct st_context *\nst_create_context(int api)\n{\n   st_init();\n}\nvoid\nst_other(void)\n{\n}\n',
    Z + 'zink_types.h': 'struct zink_screen {\n   int lock;\n};\nenum zink_kind {\n   ZINK_A,\n   ZINK_B,\n};\n#define ZINK_LIMIT 4\nstatic inline int\nzink_id(int a)\n{\n   return a;\n}\n',
    Z + 'zink_compiler.c': '#include "zink_types.h"\n'
                           'static const int table[] = {\n   1, 2,\n};\n'
                           'static bool\npass(int a)\n{\n#if A\n   if (a) {\n#else\n   if (!a) {\n#endif\n      return table[0] == \'{\';\n   }\n   return "}" != 0;\n}\n'
                           'static void\noptimize_nir(int s)\n{\n   pass(s + ZINK_LIMIT);\n}\n'
                           'void\nzink_screen_init_compiler(struct zink_screen *screen)\n{\n   static const struct options o = {\n      .a = true,\n   };\n}\n'
                           'void\nzink_shader_finalize(void)\n{\n   optimize_nir(ZINK_B); /* gfx_shader_prune */\n   zink_shared();\n}\n'
                           'bool\ngfx_shader_prune(void)\n{\n   return 0;\n}\n',
    Z + 'zink_program.c': 'int\nzink_shared(void)\n{\n   return 3;\n}\nstatic int\ntable(void)\n{\n   return 4;\n}\n',
    Z + 'zink_screen.c': ''.join('static void\n%s(void)\n{\n   zink_id(1);\n}\n' % f for f in cid.GL_SLICES[Z + 'zink_screen.c']) + 'void\nzink_create(void)\n{\n   lock_init();\n}\n',
    Z + 'zink_device_info.py': 'y = 1\n',
    Z + 'nir_to_spirv/zink_nir_algebraic.py': 'z = 1\n',
    'src/amd/compiler/aco.cpp': '\n',
}

# (file, old text, new text) on the small tree
SMALL_KEPT = {
    'a field of the screen': (Z + 'zink_types.h', 'int lock;', 'int lock, other;'),
    'the end of a program': (Z + 'zink_compiler.c', 'return 0;', 'return 1;'),
    'the start of the screen': (Z + 'zink_screen.c', 'lock_init();', 'lock_init(); more();'),
    'a function that has the name of a table in the slice': (Z + 'zink_program.c', 'return 4;', 'return 5;'),
    'glFlush': ('src/mesa/main/context.c', '_mesa_flush(void)\n{', '_mesa_flush(void)\n{\n   x();'),
    'the trim of deleted textures': ('src/mesa/state_tracker/st_context.c', 'st_trim_current(void)\n{', 'st_trim_current(void)\n{\n   x();'),
    'a texture upload': ('src/mesa/state_tracker/st_cb_texture.c', '\n', '\nint x;\n'),
    'the buffer objects': ('src/mesa/main/bufferobj.c', '\n', '\nint x;\n'),
    'a call on buffer objects': ('src/mesa/main/bufferobj.h', '\n', 'int x(void);\n'),
    'the disk cache': ('src/util/disk_cache.c', '\n', '\nint x;\n'),
    'the HUD': ('src/gallium/auxiliary/hud/hud_context.c', '\n', 'int x;\n'),
    'ACO (RADV has its own id)': ('src/amd/compiler/aco.cpp', '\n', 'int x;\n'),
}
SMALL_CHANGED = {
    'the GLSL linker': ('src/compiler/glsl/linker.cpp', '\n', '\nint x;\n'),
    'a NIR generator': ('src/compiler/nir/nir_opcodes.py', '1', '2'),
    'a struct a linked program is stored from': ('src/mesa/main/mtypes.h', 'int a;', 'int a, b;'),
    'the state tracker\'s NIR': ('src/mesa/state_tracker/st_glsl_to_nir.cpp', '\n', '\nint x;\n'),
    'Gallium\'s NIR': ('src/gallium/auxiliary/nir/tgsi_to_nir.c', '\n', 'int x;\n'),
    'the default caps': ('src/gallium/auxiliary/util/u_screen.c', '\n', 'int x;\n'),
    'the NIR options': (Z + 'zink_compiler.c', '.a = true', '.a = false'),
    'a pass two calls down, after an #if that opens a brace twice': (Z + 'zink_compiler.c', 'return "}" != 0', 'return "}" != 1'),
    'a table a pass reads': (Z + 'zink_compiler.c', '1, 2,', '1, 3,'),
    'a macro of a header': (Z + 'zink_types.h', 'ZINK_LIMIT 4', 'ZINK_LIMIT 5'),
    'an enum of a header': (Z + 'zink_types.h', 'ZINK_A,\n', 'ZINK_A,\n   ZINK_C,\n'),
    'an inline function of a header': (Z + 'zink_types.h', 'return a;', 'return a + 1;'),
    'a function of another Zink file': (Z + 'zink_program.c', 'return 3;', 'return 4;'),
    'a cap': (Z + 'zink_screen.c', 'zink_init_screen_caps(void)\n{', 'zink_init_screen_caps(void)\n{\n   x();'),
    'the device features': (Z + 'zink_device_info.py', '1', '2'),
    'the limits of a context': ('src/mesa/main/context.c', 'return 1;', 'return 2;'),
    'what a context is created with': ('src/mesa/state_tracker/st_context.c', 'hook(', 'x(); hook('),
}

# The same on Mesa's own files.
REAL_KEPT = {
    'a field of the screen': (Z + 'zink_types.h', 'struct zink_screen {\n', 'struct zink_screen {\n   int cache_id_test;\n'),
    'a field of the context': (Z + 'zink_types.h', 'struct zink_context {\n', 'struct zink_context {\n   int cache_id_test;\n'),
    'the end of a shader': (Z + 'zink_compiler.c', '\nzink_shader_free(struct zink_screen *screen, struct zink_shader *shader)\n{\n',
                            '\nzink_shader_free(struct zink_screen *screen, struct zink_shader *shader)\n{\n   cache_id_test();\n'),
    'the end of the screen': (Z + 'zink_screen.c', '\nzink_destroy_screen(struct pipe_screen *pscreen)\n{\n', '\nzink_destroy_screen(struct pipe_screen *pscreen)\n{\n   cache_id_test();\n'),
    'a batch': (Z + 'zink_batch.c', '#include "zink_batch.h"\n', '#include "zink_batch.h"\nint cache_id_test;\n'),
    'the buffer objects': ('src/mesa/main/bufferobj.c', '#include "bufferobj.h"\n', '#include "bufferobj.h"\nint cache_id_test;\n'),
    'a texture upload': ('src/mesa/state_tracker/st_cb_texture.c', '#include "main/texobj.h"\n', '#include "main/texobj.h"\nint cache_id_test;\n'),
}
REAL_CHANGED = {
    'a NIR option': (Z + 'zink_compiler.c', '.lower_scmp = true,', '.lower_scmp = false,'),
    'a pass of optimize_nir': (Z + 'zink_compiler.c', '.expensive_alu_ok = true,', '.expensive_alu_ok = false,'),
    'the cost callback': (Z + 'zink_compiler.c', 'consumer->info.gs.vertices_in == 2 ? 20 : 14;', 'consumer->info.gs.vertices_in == 2 ? 21 : 14;'),
    'a limit of the stages': (Z + 'zink_screen.c', 'caps->max_outputs = MIN2(max_out, 64);', 'caps->max_outputs = MIN2(max_out, 32);'),
    'the state tracker\'s variants': ('src/mesa/state_tracker/st_context.c', 'st->screen->caps.flatshade &&', '!st->screen->caps.flatshade &&'),
    'the GLSL cache': ('src/compiler/glsl/serialize.cpp', '#include "main/shaderobj.h"\n', '#include "main/shaderobj.h"\nint cache_id_test;\n'),
}

failures = 0


def check(name, condition):
    global failures
    print(('ok   ' if condition else 'FAIL ') + name)
    failures += not condition


def edits(root, where, kept, changed):
    base = cid.gl_content(root, ['-DX'])
    check('%s: the id is 40 hex digits and stable' % where, len(base) == 40 and int(base, 16) >= 0 and base == cid.gl_content(root, ['-DX']))
    check('%s: a flag changes the id' % where, base != cid.gl_content(root, ['-DY']))
    for expect, group in ((True, kept), (False, changed)):
        for name, (rel, old, new) in group.items():
            path = root / rel
            text = path.read_text()
            if old not in text:
                check('%s: %s: the text to edit is in %s' % (where, name, rel), False)
                continue
            path.write_text(text.replace(old, new, 1))
            same = cid.gl_content(root, ['-DX']) == base
            path.write_text(text)
            check('%s: %s the id: %s' % (where, 'keeps' if expect else 'changes', name), same == expect)
    return base


def refused(name, rel, text, root):
    path = root / rel
    old = path.read_text()
    path.write_text(text)
    try:
        cid.gl_content(root)
        check('refused: ' + name, False)
    except SystemExit:
        check('refused: ' + name, True)
    path.write_text(old)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--src')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='gl-cache-id-') as scratch:
        root = Path(scratch) / 'small'
        for rel, text in FILES.items():
            (root / rel).parent.mkdir(parents=True, exist_ok=True)
            (root / rel).write_text(text)
        base = edits(root, 'small tree', SMALL_KEPT, SMALL_CHANGED)
        refused('a file whose braces do not close', Z + 'zink_compiler.c', FILES[Z + 'zink_compiler.c'] + 'void\nf(void)\n{\n', root)
        refused('a slice whose function is gone', Z + 'zink_screen.c', 'int x;\n', root)
        cid.GL_RELEASED[base] = 'a' * 40
        check('released sources keep the name they had', cid.gl_cache_id(root, ['-DX']) == 'a' * 40 and cid.gl_cache_id(root, ['-DY']) == cid.gl_content(root, ['-DY']))
        if args.src:
            root = Path(scratch) / 'mesa'
            for part in cid.GL_ROOTS + (Z.rstrip('/'),):
                shutil.copytree(Path(args.src) / part, root / part, symlinks=True)
            edits(root, 'Mesa', REAL_KEPT, REAL_CHANGED)
            for rel, text in cid.slices(root).items():
                print('     %s: %d of %d bytes count' % (rel, len(text), (root / rel).stat().st_size))
    sys.exit(1 if failures else 0)


if __name__ == '__main__':
    main()
