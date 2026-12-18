#!/usr/bin/env python3
"""The cache id's proof: shader binaries of builds that keep the same id are byte-identical (host test, run on kvmhost).

A corpus of GLSL shaders (a checkout of github.com/SaschaWillems/Vulkan, shaders/glsl: 300 shaders of vertex, fragment, geometry, tessellation and compute
stages) is compiled to SPIR-V (glslangValidator) and made into pipelines on a RADV host-model library (radv-cache-id-corpus.c: the layout, vertex input and
attachments come from the shaders' own interface). The pipeline cache's data holds every shader binary as RADV caches it, under the keys RADV looks them up
by. Two builds are compared object by object, by key:
  - a key in both: the objects must be byte-identical when the two builds have the same cache id (a build whose id differs is never read by the other);
  - a key in one only: the build's compiler inputs or the pipeline differ, so the other never finds it: reported, not an error.

  radv-cache-id-corpus.py prepare --glsl DIR --work WORK          make WORK/manifest and the SPIR-V
  radv-cache-id-corpus.py run --lib LIB.so --work WORK --name N     create the pipelines; WORK/N.cache and WORK/N.log
  radv-cache-id-corpus.py compare --work WORK A B                   exit 0 when every key both have is byte-identical
Building the harness: cc -O1 -I MESA/include -I SPIRV-Reflect -o WORK/corpus radv-cache-id-corpus.c SPIRV-Reflect/spirv_reflect.c -ldl
"""
import argparse
import hashlib
import struct
import subprocess
import sys
from collections import Counter
from pathlib import Path

STAGES = ('vert', 'frag', 'geom', 'tesc', 'tese')
# Extensions the host model's RADV does not implement or that need an application's own setup (the compiler is not what they test).
SKIP = ('descriptorheap', 'raytracing', 'rayquery', 'mesh', 'rayt')


def prepare(glsl, work):
    glsl, work = Path(glsl).resolve(), Path(work).resolve()
    spv = work / 'spv'
    spv.mkdir(parents=True, exist_ok=True)
    groups = {}
    compiled = failed = 0
    for source in sorted(glsl.rglob('*')):
        stage = source.suffix[1:]
        if stage not in STAGES + ('comp',) or any(k in source.relative_to(glsl).as_posix() for k in SKIP):
            continue
        out = spv / (source.relative_to(glsl).as_posix().replace('/', '__') + '.spv')
        result = subprocess.run(['glslangValidator', '-V', '--target-env', 'vulkan1.3', '-o', str(out), str(source)],
                                capture_output=True, text=True, cwd=source.parent)
        if result.returncode:
            failed += 1
            continue
        compiled += 1
        groups.setdefault((source.parent, source.stem if stage != 'comp' else source.name), {})[stage] = out
    lines = []
    for (directory, stem), stages in sorted(groups.items(), key=lambda g: (str(g[0][0]), g[0][1])):
        name = '%s/%s' % (directory.relative_to(glsl).as_posix(), stem)
        if 'comp' in stages:
            lines.append('C %s %s' % (name.replace(' ', '_'), stages['comp']))
        elif 'vert' in stages:
            lines.append('G %s %s' % (name.replace(' ', '_'), ' '.join(str(stages[s]) for s in STAGES if s in stages)))
    (work / 'manifest').write_text('\n'.join(lines) + '\n')
    print('shaders compiled %d, failed %d, pipelines %d' % (compiled, failed, len(lines)))


def objects(path):
    data = Path(path).read_bytes()
    header, count = data[:32], struct.unpack_from('<I', data, 32)[0]
    pos, result = 36, {}
    for _ in range(count):
        kind, key_size, size = struct.unpack_from('<III', data, pos)
        pos += 12
        key = data[pos:pos + key_size]
        pos = (pos + key_size + 7) & ~7
        result[(kind, key)] = data[pos:pos + size]
        pos += size
    return header, result


def compare(work, a, b):
    ha, oa = objects(Path(work) / (a + '.cache'))
    hb, ob = objects(Path(work) / (b + '.cache'))
    common = sorted(set(oa) & set(ob))
    different = [k for k in common if oa[k] != ob[k]]
    kinds = Counter(k[0] for k in common)
    print('%s: %d objects; %s: %d objects; keys in both: %d (by type %s); only in %s: %d; only in %s: %d' %
          (a, len(oa), b, len(ob), len(common), dict(sorted(kinds.items())), a, len(set(oa) - set(ob)), b, len(set(ob) - set(oa))))
    print('cache uuid %s: %s, %s' % ('equal' if ha[16:] == hb[16:] else 'DIFFERENT', ha[16:].hex(), hb[16:].hex()))
    print('keys in both whose bytes differ: %d' % len(different))
    for key in different[:5]:
        x, y = oa[key], ob[key]
        at = next((i for i in range(min(len(x), len(y))) if x[i] != y[i]), min(len(x), len(y)))
        print('  type %d key %s sizes %d %d first difference at %d' % (key[0], key[1][:8].hex(), len(x), len(y), at))
    return 1 if different else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('prepare')
    p.add_argument('--glsl', required=True)
    p.add_argument('--work', required=True)
    p = sub.add_parser('run')
    p.add_argument('--lib', required=True)
    p.add_argument('--work', required=True)
    p.add_argument('--name', required=True)
    p = sub.add_parser('compare')
    p.add_argument('--work', required=True)
    p.add_argument('a')
    p.add_argument('b')
    args = parser.parse_args()
    if args.cmd == 'prepare':
        prepare(args.glsl, args.work)
    elif args.cmd == 'run':
        work = Path(args.work)
        env = {'PATH': '/usr/bin:/bin', 'MESA_SHADER_CACHE_DISABLE': 'true', 'RADV_DEBUG': ''}
        subprocess.run([str(work / 'corpus'), args.lib, str(work / 'manifest'), str(work / (args.name + '.cache')),
                        str(work / (args.name + '.log'))], check=True, env=env)
    else:
        sys.exit(compare(args.work, args.a, args.b))


if __name__ == '__main__':
    main()
