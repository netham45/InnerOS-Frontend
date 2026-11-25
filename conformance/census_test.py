#!/usr/bin/env python3
"""Host proof of the allocation census (common/census, compositor/src/backend/ps5/alloc_site.c, deps/mesa/ps5_alloc_dso_wrap.c).

  python3 conformance/census_test.py            # fixture + wrapper tests on the real sources, then every mutant must FAIL them

Real build, not a model: the executable is linked with GNU ld --wrap and exports ps5wl_alloc_site_dso_event exactly as compositor/meson.build does; the
stand-in DSO is linked with the Mesa wrapper object and --wrap exactly as cross/compiler.sh does; the Mesa wrapper's hidden visibility mirrors the PS5
link (public-loader.dyn exports no __wrap_*). Mutants are copies of the sources with one line broken; a mutant that still passes is a test hole.
Prints CENSUS_TEST_RESULT PASS only when the unmutated build passes and every mutant is killed."""
import os, shutil, subprocess, sys, tempfile, pathlib, re

ROOT = pathlib.Path(__file__).resolve().parent.parent
WRAPS = ','.join('--wrap=' + n for n in ('malloc', 'calloc', 'realloc', 'free', 'posix_memalign', 'aligned_alloc', 'memalign', 'mmap', 'munmap'))
FILES = ['common/census/ps5wl_census.c', 'common/census/ps5wl_census.h', 'common/census/ps5wl_vmcensus.c', 'common/census/ps5wl_vmcensus.h',
         'compositor/src/backend/ps5/alloc_site.c', 'compositor/src/backend/ps5/alloc_site.h', 'compositor/src/mmap_census.h', 'deps/mesa/ps5_alloc_dso_wrap.c',
         'conformance/tools/census_fixture.c', 'conformance/tools/census_wrap/main.c', 'conformance/tools/census_wrap/dso.c',
         'conformance/tools/census_wrap/wlr/util/log.h']

MUTANTS = [
    # (name, file, old, new)
    ('core: free forgets the live bytes of the wrong site', 'common/census/ps5wl_census.c', 'atomic_fetch_sub_explicit(&s->live_bytes, bytes, RELAXED);', 'atomic_fetch_sub_explicit(&s->live_bytes, 1, RELAXED);'),
    ('core: free does not decrement live count', 'common/census/ps5wl_census.c', 'atomic_fetch_sub_explicit(&s->live_n, 1, RELAXED);\n    atomic_fetch_sub_explicit(&s->live_bytes', 'atomic_fetch_sub_explicit(&s->live_n, 0, RELAXED);\n    atomic_fetch_sub_explicit(&s->live_bytes'),
    ('wrapper: DSO free is not reported', 'deps/mesa/ps5_alloc_dso_wrap.c', 'ps5wl_alloc_site_dso_event(ptr, NULL, 0, FRAME, 2, 0);', ';'),
    ('wrapper: DSO realloc does not retire the old block', 'deps/mesa/ps5_alloc_dso_wrap.c', 'ps5wl_alloc_site_dso_event(ptr, result, size, FRAME, 1, 0);', 'ps5wl_alloc_site_dso_event(NULL, result, size, FRAME, 1, 0);'),
    ('wrapper: DSO posix_memalign is not reported', 'deps/mesa/ps5_alloc_dso_wrap.c', 'ps5wl_alloc_site_dso_event(NULL, *out, size, FRAME, 0, 0);', ';'),
    ('wrapper: DSO munmap is not reported', 'deps/mesa/ps5_alloc_dso_wrap.c', 'ps5wl_alloc_site_dso_event(ptr, NULL, size, FRAME, 4, 0);', ';'),
    ('exe: __wrap_free does not unregister', 'compositor/src/backend/ps5/alloc_site.c', '\tif (ptr) ps5wl_census_free(ptr);\n\t__real_free(ptr);', '\t__real_free(ptr);'),
    ('exe: __wrap_realloc keeps the old block live', 'compositor/src/backend/ps5/alloc_site.c', '\t\tif (old) ps5wl_census_free(old);\n\t\tnote_alloc(ptr, size, (uintptr_t)__builtin_frame_address(0));\n\t}\n\treturn ptr;', '\t\tnote_alloc(ptr, size, (uintptr_t)__builtin_frame_address(0));\n\t}\n\treturn ptr;'),
    ('exe: site is the wrapper itself (frame walk skipped)', 'compositor/src/backend/ps5/alloc_site.c', 'note_alloc(ptr, size, (uintptr_t)__builtin_frame_address(0));\n\treturn ptr;\n}\n__attribute__((noinline)) void *__wrap_calloc', 'note_alloc(ptr, size, 0);\n\treturn ptr;\n}\n__attribute__((noinline)) void *__wrap_calloc'),
    ('vmcensus: new entries not detected', 'common/census/ps5wl_vmcensus.c', 'if (have_prev && !was_present(e[i].start)) {', 'if (0) {'),
    ('vmcensus: adjacency of same-attribute neighbours misclassified', 'common/census/ps5wl_vmcensus.c', 'if (same) adjacent_same++; else adjacent_diff++;', 'adjacent_diff++;'),
    ('core: cross-thread frees are not counted', 'common/census/ps5wl_census.c', 'if (TAG_OF(site) != thread_tag()) {', 'if (0) {'),
    ('core: allocations are not tagged with their thread', 'common/census/ps5wl_census.c', 'const uint32_t key = (uint32_t)si | thread_tag() << 16;', 'const uint32_t key = (uint32_t)si;'),
    ('core: a free releases the entry under its thread tag instead of its site', 'common/census/ps5wl_census.c', 'site_sub(&sites[SITE_OF(site)], usable, cls);', 'site_sub(&sites[TAG_OF(site) % SITES], usable, cls);'),
    ('core: top-xfree ranks by total, not since the last report', 'common/census/ps5wl_census.c', 'xb > s->prev_xfree_bytes ? xb - s->prev_xfree_bytes : 0', 'xb'),
    ('core: cross-thread frees are not counted per size class', 'common/census/ps5wl_census.c', 'atomic_fetch_add_explicit(&xclasses[class_of(usable)].n, 1, RELAXED);', ';'),
]

def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)

def build_and_test(src: pathlib.Path):
    out = []
    cflags = ['-O1', '-g', '-fno-omit-frame-pointer', '-fno-optimize-sibling-calls', '-pthread']
    fx = run(['gcc', *cflags, f'-I{src}/common/census', f'{src}/conformance/tools/census_fixture.c', f'{src}/common/census/ps5wl_census.c',
              f'{src}/common/census/ps5wl_vmcensus.c', '-o', f'{src}/fixture'])
    if fx.returncode:
        return 'BUILD-FAIL fixture: ' + fx.stderr[-400:]
    r = run([f'{src}/fixture'], timeout=300)
    out.append(('fixture', r.returncode == 0 and 'CENSUS_FIXTURE PASS' in r.stdout, r.stdout[-600:]))
    w = f'{src}/conformance/tools/census_wrap'
    ld = ['-Wl,' + WRAPS]
    a = run(['gcc', *cflags, '-fPIC', '-shared', f'{w}/dso.c', '-c', '-o', f'{src}/dso.o'])
    b = run(['gcc', *cflags, '-fPIC', '-fvisibility=hidden', f'-I{src}/compositor/src', '-c', f'{src}/deps/mesa/ps5_alloc_dso_wrap.c', '-o', f'{src}/wrap.o'])
    c = run(['gcc', '-shared', f'{src}/dso.o', f'{src}/wrap.o', '-o', f'{src}/libdso.so', *ld, '-Wl,-soname,libdso.so', '-Wl,--unresolved-symbols=ignore-in-object-files'])
    d = run(['gcc', *cflags, f'-I{w}', f'-I{src}/compositor/src', f'-I{src}/common/census', '-DPS5WL_ALLOC_CENSUS=1', f'{w}/main.c',
             f'{src}/compositor/src/backend/ps5/alloc_site.c', f'{src}/common/census/ps5wl_census.c', '-o', f'{src}/exe', f'-L{src}', '-ldso',
             f'-Wl,-rpath,{src}', *ld, '-Wl,--export-dynamic-symbol=ps5wl_alloc_site_dso_event', '-Wl,--export-dynamic-symbol=ps5wl_alloc_site_dso_module'])
    for step in (a, b, c, d):
        if step.returncode:
            return 'BUILD-FAIL wrapper: ' + step.stderr[-400:]
    r = run([f'{src}/exe'], timeout=120)
    out.append(('wrapper', r.returncode == 0 and 'CENSUS_WRAP_DONE failures=0' in r.stdout, r.stdout[-900:]))
    return out

def main():
    tmp = pathlib.Path(tempfile.mkdtemp(prefix='census-test-', dir=str(ROOT / 'build' / 'pmem')))
    try:
        def stage(name):
            d = tmp / name
            for f in FILES:
                (d / f).parent.mkdir(parents=True, exist_ok=True)
                shutil.copy(ROOT / f, d / f)
            return d
        base = stage('base')
        res = build_and_test(base)
        if isinstance(res, str):
            print(res); print('CENSUS_TEST_RESULT FAIL'); return 1
        ok = all(p for _, p, _ in res)
        for n, p, o in res:
            print(f'base {n}: {"PASS" if p else "FAIL"}')
            if not p: print(o)
        survived = []
        for i, (name, f, old, new) in enumerate(MUTANTS):
            d = stage(f'm{i}')
            text = (d / f).read_text()
            if old not in text:
                print(f'MUTANT SETUP BROKEN: {name}: pattern not found'); survived.append(name); continue
            (d / f).write_text(text.replace(old, new, 1))
            r = build_and_test(d)
            killed = isinstance(r, str) or not all(p for _, p, _ in r)
            how = r if isinstance(r, str) else ','.join(n for n, p, _ in r if not p)
            print(f'mutant {i + 1}: {name}: {"KILLED by " + how[:80] if killed else "SURVIVED"}')
            if not killed: survived.append(name)
        good = ok and not survived
        print('CENSUS_TEST_RESULT', 'PASS' if good else 'FAIL', f'({len(MUTANTS) - len(survived)}/{len(MUTANTS)} mutants killed)')
        return 0 if good else 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

sys.exit(main())
