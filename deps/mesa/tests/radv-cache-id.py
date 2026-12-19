#!/usr/bin/env python3
"""Host test of deps/mesa/cache_id.py, RADV's shader cache id.

The id changes when something that can change a compiled shader changes and not otherwise:
  - a change to the queue, the command buffer, the PS5 winsys or the disk cache's C files (and to a winsys header no compile file includes, and to the memory / balloon /
    counter headers cache_id.NEUTRAL_HEADERS names) keeps it;
  - a change to ACO, NIR, the RADV compile files, a header a compile file includes (also through a winsys header), a generator script, an XML registry,
    a .cl shader, a build file, a new source file, or the flags, changes it.

  radv-cache-id.py                          the rules, on a small tree
  radv-cache-id.py --src SRC --build BUILD  also: every file a compile unit of the build read (ninja -t deps) that is in the hashed roots is hashed, for
                                            all units but the denied ones (run where BUILD was built: the container of the host-model build)
"""
import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import cache_id as cid

FILES = {
    'include/vulkan/vulkan_core.h': '/* api */\n',
    'src/util/macros.h': '#define M 1\n',
    'src/util/disk_cache.c': '#include "util/macros.h"\n',
    'src/compiler/nir/nir.c': '#include "util/macros.h"\n#include "nir.h"\n',
    'src/compiler/nir/nir.h': '',
    'src/compiler/nir/nir_opcodes.py': 'x = 1\n',
    'src/amd/compiler/aco_assembler.cpp': '#include "aco_ir.h"\n',
    'src/amd/compiler/aco_ir.h': '',
    'src/amd/common/ac_gpu_info.c': '#include "ac_gpu_info.h"\n',
    'src/amd/common/ac_gpu_info.h': '',
    'src/amd/vulkan/radv_shader.c': '#include "radv_shader.h"\n#include "winsys/ps5/radv_ps5_pf.h"\n#include "winsys/ps5/radv_ps5_winsys.h"\n#include "winsys/ps5/radv_ps5_heap_budget.h"\n#include "winsys/ps5/radv_ps5_metrics.h"\n',
    'src/amd/vulkan/radv_shader.h': '#include "vulkan/vulkan_core.h"\n',
    'src/amd/vulkan/radv_physical_device.c': '#include "radv_shader.h"\n',
    'src/amd/vulkan/radv_queue.c': '#include "winsys/ps5/radv_ps5_suspend.h"\n#include "radv_shader.h"\n',
    'src/amd/vulkan/radv_cmd_buffer.c': '#include "radv_shader.h"\n',
    'src/amd/vulkan/cl/radv_gs_compute.cl': 'kernel\n',
    'src/amd/vulkan/meson.build': "radv_files = ['radv_shader.c']\n",
    'src/amd/vulkan/winsys/ps5/radv_ps5_pf.h': '/* pf */\n',
    'src/amd/vulkan/winsys/ps5/radv_ps5_platform.h': '/* memory API and the balloon */\n',
    'src/amd/vulkan/winsys/ps5/ps5_balloon_heap.h': '/* balloon groups and runs */\n',
    'src/amd/vulkan/winsys/ps5/radv_ps5_heap_budget.h': '/* heap sizes and budgets */\n',
    'src/amd/vulkan/winsys/ps5/radv_ps5_metrics.h': '/* counters */\n',
    'src/amd/vulkan/winsys/ps5/radv_ps5_winsys.h': '#include "radv_ps5_platform.h"\n#include "ps5_balloon_heap.h"\n/* the winsys interface a compile file sees */\n',
    'src/amd/vulkan/winsys/ps5/radv_ps5_suspend.h': '/* suspend: only the queue includes it */\n',
    'src/amd/vulkan/winsys/ps5/radv_ps5_cs.c': '#include "radv_ps5_suspend.h"\n',
    'src/amd/vulkan/winsys/ps5/radv_ps5_platform.c': '#include "radv_ps5_suspend.h"\n',
    'src/vulkan/runtime/vk_pipeline_cache.c': '#include "util/macros.h"\n',
}

failures = []


def check(name, condition):
    print(('ok   ' if condition else 'FAIL ') + name)
    if not condition:
        failures.append(name)


def make(files):
    root = Path(tempfile.mkdtemp(prefix='cache-id-'))
    for rel, text in files.items():
        path = root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
    return root


def variant(change, flags=('-DX',)):
    files = dict(FILES)
    change(files)
    return cid.cache_id(make(files), flags)


def rules():
    base = cid.cache_id(make(FILES), ['-DX'])
    check('the id is 40 hex digits', len(base) == 40 and int(base, 16) >= 0)
    check('the id is stable', base == cid.cache_id(make(FILES), ['-DX']))

    def edit(path, text='/* edited */\n'):
        return lambda f: f.__setitem__(path, f[path] + text)

    def add(path):
        return lambda f: f.__setitem__(path, '/* new */\n')

    kept = {
        'queue': edit('src/amd/vulkan/radv_queue.c'),
        'command buffer': edit('src/amd/vulkan/radv_cmd_buffer.c'),
        'winsys C file': edit('src/amd/vulkan/winsys/ps5/radv_ps5_cs.c'),
        'a winsys header only the queue includes': edit('src/amd/vulkan/winsys/ps5/radv_ps5_suspend.h'),
        # the balloon patches' headers: a compile file reaches them (through the winsys interface, the profiler hook) and no shader binary depends on them
        'the memory API and the balloon header (platform.h)': edit('src/amd/vulkan/winsys/ps5/radv_ps5_platform.h'),
        'the balloon heap header': edit('src/amd/vulkan/winsys/ps5/ps5_balloon_heap.h'),
        'the heap budget header': edit('src/amd/vulkan/winsys/ps5/radv_ps5_heap_budget.h'),
        'the counters header': edit('src/amd/vulkan/winsys/ps5/radv_ps5_metrics.h'),
        'the profiler hook header (pf.h)': edit('src/amd/vulkan/winsys/ps5/radv_ps5_pf.h'),
        'the disk cache': edit('src/util/disk_cache.c'),
        'a new winsys file': add('src/amd/vulkan/winsys/ps5/radv_ps5_new.c'),
        'a README': add('src/amd/vulkan/README.md'),
        'a linker export list': add('src/amd/vulkan/vulkan_ps5.sym'),
        'a test': add('src/amd/vulkan/tests/t.c'),
    }
    for name, change in kept.items():
        check('keeps the id: ' + name, variant(change) == base)
    changed = {
        'ACO': edit('src/amd/compiler/aco_assembler.cpp'),
        'an ACO header': edit('src/amd/compiler/aco_ir.h'),
        'NIR': edit('src/compiler/nir/nir.c'),
        'a NIR generator script': edit('src/compiler/nir/nir_opcodes.py'),
        'ac_gpu_info': edit('src/amd/common/ac_gpu_info.c'),
        'a RADV compile file': edit('src/amd/vulkan/radv_shader.c'),
        'a RADV header': edit('src/amd/vulkan/radv_shader.h'),
        'the physical device (it fills the compiler inputs)': edit('src/amd/vulkan/radv_physical_device.c'),
        'the winsys interface header a compile file includes': edit('src/amd/vulkan/winsys/ps5/radv_ps5_winsys.h'),
        'a .cl shader': edit('src/amd/vulkan/cl/radv_gs_compute.cl'),
        'a build file': edit('src/amd/vulkan/meson.build'),
        'the Vulkan runtime': edit('src/vulkan/runtime/vk_pipeline_cache.c'),
        'a util header': edit('src/util/macros.h'),
        'a public header': edit('include/vulkan/vulkan_core.h'),
        'a new compile file': add('src/amd/vulkan/radv_new.c'),
        'a new ACO file': add('src/amd/compiler/aco_new.cpp'),
        'a file removed': lambda f: f.pop('src/amd/compiler/aco_assembler.cpp'),
    }
    for name, change in changed.items():
        check('changes the id: ' + name, variant(change) != base)
    check('changes the id: a flag', cid.cache_id(make(FILES), ['-DY']) != base)
    check('keeps the id: the flags in another order', cid.cache_id(make(FILES), ['-DX', '-DA']) == cid.cache_id(make(FILES), ['-DA', '-DX']))
    # A header reached only inside a disabled #if, or under a name that exists twice, still counts: the closure is a superset of what a compiler reads.
    guarded = dict(FILES)
    guarded['src/amd/vulkan/radv_shader.c'] += '#if 0\n#include "extra.h"\n#endif\n'
    guarded['src/compiler/nir/extra.h'] = '/* a */\n'
    guarded_edit = dict(guarded)
    guarded_edit['src/compiler/nir/extra.h'] = '/* b */\n'
    check('changes the id: a header in a disabled #if',
          cid.cache_id(make(guarded), ['-DX']) != cid.cache_id(make(guarded_edit), ['-DX']))
    twice = dict(FILES)
    twice['src/amd/vulkan/radv_shader.c'] += '#include "common.h"\n'
    twice['src/amd/vulkan/common.h'] = '/* a */\n'
    twice['src/compiler/other/common.h'] = '/* a */\n'
    twice_edit = dict(twice)
    twice_edit['src/compiler/other/common.h'] = '/* b */\n'
    check('changes the id: a header whose name exists twice',
          cid.cache_id(make(twice), ['-DX']) != cid.cache_id(make(twice_edit), ['-DX']))
    only_queue = dict(FILES)
    only_queue['src/amd/vulkan/radv_queue.c'] += '#include "queue_only.h"\n'
    only_queue['src/amd/vulkan/queue_only.h'] = '/* a */\n'
    changed_queue_header = dict(only_queue)
    changed_queue_header['src/amd/vulkan/queue_only.h'] = '/* b */\n'
    check('keeps the id: a header only the queue includes',
          cid.cache_id(make(only_queue), ['-DX']) == cid.cache_id(make(changed_queue_header), ['-DX']))
    macro = dict(FILES)
    macro['src/amd/vulkan/radv_shader.c'] += '#include CONFIG_H\n'
    try:
        cid.cache_id(make(macro), ['-DX'])
        check('an #include of a macro is refused', False)
    except SystemExit:
        check('an #include of a macro is refused', True)


def real(src, build, target):
    src, build = Path(src).resolve(), Path(build).resolve()
    hashed = set(cid.hashed_files(src))
    out = subprocess.run(['ninja', '-C', str(build), '-t', 'deps'], capture_output=True, text=True, check=True).stdout
    units, current = [], None
    for line in out.splitlines():
        if line and not line[0].isspace():
            current = [line.split(':')[0], []]
            units.append(current)
        elif current is not None and line.strip():
            current[1].append(line.strip())
    checked = missing = 0
    missed = {}
    outside = {}
    denied_reads = set()
    for obj, deps in units:
        if not deps:
            continue
        source = os.path.normpath(build / deps[0])
        try:
            rel = Path(source).relative_to(src).as_posix()
        except ValueError:
            continue
        if cid.denied(rel):
            for dep in deps:
                denied_reads.add(os.path.normpath(build / dep))
            continue
        if not rel.startswith(cid.ROOTS):
            continue
        checked += 1
        for dep in deps:
            path = os.path.normpath(build / dep)
            try:
                d = Path(path).relative_to(src).as_posix()
            except ValueError:
                continue
            if d.startswith(cid.ROOTS) and d.endswith(cid.SOURCE_SUFFIXES + cid.HEADER_SUFFIXES) and d not in hashed and d not in cid.NEUTRAL_HEADERS:
                missed.setdefault(d, obj)
            elif not d.startswith(cid.ROOTS) and not d.startswith(cid.OUTSIDE_OK):
                outside.setdefault(d, obj)
    # Everything the library is built from, transitively, generators and their inputs included.
    inputs = subprocess.run(['ninja', '-C', str(build), '-t', 'inputs', target], capture_output=True, text=True, check=True).stdout.split()
    for line in inputs:
        try:
            d = Path(os.path.normpath(build / line)).relative_to(src).as_posix()
        except ValueError:
            continue
        if d.startswith(cid.ROOTS):
            if os.path.normpath(build / line) in denied_reads and d not in missed:
                continue  # read by the denied units only (a header of the queue)
            if not cid.denied(d) and d not in cid.NEUTRAL_HEADERS and d not in hashed and not d.endswith(cid.IGNORED_SUFFIXES) and not any(p in '/' + d for p in cid.IGNORED_PARTS):
                missed.setdefault(d, 'the inputs of ' + target)
        elif not d.startswith(cid.OUTSIDE_OK):
            outside.setdefault(d, 'the inputs of ' + target)
    print('%d compile units read by the build checked against %d hashed files (%d inputs of %s)' % (checked, len(hashed), len(inputs), target))
    for d, obj in sorted(missed.items())[:20]:
        print('  read by %s but not hashed: %s' % (obj, d))
    check('every file a hashed compile unit read is hashed', checked > 0 and not missed)
    for d, obj in sorted(outside.items())[:20]:
        print('  read by %s outside the hashed roots: %s' % (obj, d))
    check('no file a hashed compile unit read is outside the hashed roots', not outside)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--src')
    parser.add_argument('--build')
    parser.add_argument('--target', default='src/amd/vulkan/libvulkan_radeon.so')
    args = parser.parse_args()
    rules()
    if args.src and args.build:
        real(args.src, args.build, args.target)
    sys.exit(1 if failures else 0)
