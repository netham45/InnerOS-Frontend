#!/usr/bin/env python3
"""Host check of tools/venus-pc-readout.py: a shared object with known functions, a log of sampler lines whose offsets point into them, and the readout's answers.

Cases: samples resolve to the function that holds the offset (and not its neighbour), per Vulkan command with its name from the protocol header; a libkernel leaf is
a wait attributed to its caller frame; --ring-class compile keeps only the rings the `venus sched` lines give a 16 KiB capacity; the time window; a log without sampler
lines exits 1; an offset with no symbol prints as it is.  --mutants re-runs the cases against copies of the readout with one rule removed each; every mutant must fail."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

TOOL = Path(__file__).resolve().parent.parent / 'venus-pc-readout.py'

LIB_C = r'''
__attribute__((noinline)) int aco_live_var_analysis(int x) { for (int i = 0; i < 100; i++) x = x * 3 + i; return x; }
__attribute__((noinline)) int radv_pipeline_cache_lookup(int x) { return aco_live_var_analysis(x) + 1; }
__attribute__((noinline)) int nir_opt_dce(int x) { for (int i = 0; i < 50; i++) x ^= i * 7; return x; }
'''
DEFINES = '''VK_COMMAND_TYPE_vkQueueSubmit_EXT = 18,
VK_COMMAND_TYPE_vkCreateComputePipelines_EXT = 66,
VK_COMMAND_TYPE_vkCreateGraphicsPipelines_EXT = 65,
'''


def symbol_offsets(lib):
    out = subprocess.run(['nm', '-n', '--defined-only', str(lib)], capture_output=True, text=True, check=True).stdout
    return {line.split()[2]: int(line.split()[0], 16) for line in out.splitlines() if len(line.split()) == 3 and line.split()[1] in 'Tt'}


def pc_line(ms, ring, op, n, pc, frames=('libvulkan.so.1+0x1', 'libvulkan.so.1+0x2'), tid=101, ctx=41, outer=None):
    return (f'[{ms} ms] ps5wl-compositor: gpud venus pc tid={tid} ctx={ctx} ring={ring} op={op} n={n} pc={pc} sym=- '
            f'example_frames={frames[0]},{frames[1]} stack_top_candidate=0x0 frame_syms=-,-' + (f' outer={outer} outer_sym=-' if outer else ''))


class Readout(unittest.TestCase):
    tool = TOOL

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix='hl-pcreadout-'))
        src = cls.tmp / 'lib.c'
        src.write_text(LIB_C)
        cls.sym = cls.tmp / 'sym'
        cls.sym.mkdir()
        subprocess.run(['gcc', '-shared', '-fPIC', '-O1', '-Wl,--build-id=sha1', '-o', str(cls.sym / 'libvulkan.so.1'), str(src)], check=True)
        cls.off = symbol_offsets(cls.sym / 'libvulkan.so.1')
        (cls.tmp / 'defs.h').write_text(DEFINES)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def run_tool(self, lines, *args):
        log = self.tmp / 'log.txt'
        log.write_text('\n'.join(lines) + '\n')
        r = subprocess.run([sys.executable, str(self.tool), str(log), '--symbols', str(self.sym), '--ops', str(self.tmp / 'defs.h'), *args],
                           capture_output=True, text=True)
        self.err = r.stderr
        return r.returncode, r.stdout

    def test_functions_per_command(self):
        a, b = self.off['aco_live_var_analysis'], self.off['nir_opt_dce']
        lines = [pc_line(1000, '7f01', 66, 30, f'libvulkan.so.1+{a + 8:#x}'),
                 pc_line(1000, '7f01', 66, 5, f'libvulkan.so.1+{b + 4:#x}'),
                 pc_line(1000, '7f01', 18, 9, f'libvulkan.so.1+{b + 4:#x}')]
        rc, out = self.run_tool(lines)
        self.assertEqual(rc, 0)
        section = out.split('vkCreateComputePipelines (66)')[1].split('\n\n')[0]
        self.assertIn('35 samples', section)
        self.assertRegex(section, r'30 .*aco_live_var_analysis')
        self.assertRegex(section, r'5 .*nir_opt_dce')
        self.assertNotIn('nir_opt_dce', section.split('aco_live_var_analysis')[0].split('\n', 1)[1])   # the larger bin is listed first
        self.assertIn('vkQueueSubmit (18): 9 samples', out)

    def test_between_commands_has_its_own_section(self):
        a = self.off['nir_opt_dce']
        lines = [pc_line(1000, '7f01', 4294967295, 40, f'libvulkan.so.1+{a + 4:#x}'), pc_line(1000, '7f01', 18, 9, f'libvulkan.so.1+{a + 4:#x}')]
        rc, out = self.run_tool(lines)
        self.assertEqual(rc, 0)
        self.assertIn('between commands (batch copy, head publish, batch end) (4294967295): 40 samples', out)
        self.assertIn('vkQueueSubmit (18): 9 samples', out)

    def test_wait_is_attributed_to_the_caller(self):
        a = self.off['radv_pipeline_cache_lookup']
        lines = [pc_line(1000, '7f01', 66, 12, 'libkernel_sys.sprx+0x4d10', frames=(f'libvulkan.so.1+{a + 6:#x}', 'libvulkan.so.1+0x1'))]
        rc, out = self.run_tool(lines)
        self.assertEqual(rc, 0)
        self.assertRegex(out, r'12 .*WAIT in radv_pipeline_cache_lookup \[libvulkan.so.1\] \(via libkernel_sys.sprx\+0x4d10\)')

    def test_wait_is_attributed_to_the_first_frame_outside_libkernel(self):
        a = self.off['radv_pipeline_cache_lookup']
        lines = [pc_line(1000, '7f01', 66, 12, 'libkernel_sys.sprx+0x4d10', frames=('libkernel_sys.sprx+0x4d20', 'libkernel_sys.sprx+0x4d30'), outer=f'libvulkan.so.1+{a + 6:#x}')]
        rc, out = self.run_tool(lines)
        self.assertEqual(rc, 0)
        self.assertRegex(out, r'12 .*WAIT in radv_pipeline_cache_lookup \[libvulkan.so.1\] \(via libkernel_sys.sprx\+0x4d10\)')

    def test_ring_class_and_window(self):
        a = self.off['aco_live_var_analysis']
        pc = f'libvulkan.so.1+{a + 8:#x}'
        lines = ['[10 ms] ps5wl-compositor: gpud venus sched role=ring tid=5 ctx=41 ring=7f01 cap=16384 policy_rc=0',
                 '[10 ms] ps5wl-compositor: gpud venus sched role=ring tid=6 ctx=41 ring=5555 cap=131072 policy_rc=0',
                 pc_line(1000, '7f01', 66, 20, pc), pc_line(1000, '5555', 18, 8, pc), pc_line(5000, '7f01', 66, 3, pc)]
        rc, out = self.run_tool(lines, '--ring-class', 'compile')
        self.assertEqual(rc, 0)
        self.assertIn('23 in the selected rings', out)
        self.assertNotIn('vkQueueSubmit', out)
        rc, out = self.run_tool(lines, '--ring-class', 'main')
        self.assertIn('8 in the selected rings', out)
        rc, out = self.run_tool(lines, '--from-ms', '2000')
        self.assertIn('3 in the selected rings', out)

    def test_no_samples_and_unresolved(self):
        rc, out = self.run_tool(['[1 ms] nothing here'])
        self.assertEqual(rc, 1)
        rc, out = self.run_tool([pc_line(1000, '7f01', 66, 4, 'libvulkan.so.1+0x7fffff'), pc_line(1000, '7f01', 66, 2, 'libunknown.so+0x10')])
        self.assertEqual(rc, 0)
        self.assertIn('libunknown.so+0x10', out)
        self.assertIn('libvulkan.so.1+0x7fffff', out)

    def build_id(self):
        out = subprocess.run(['readelf', '-n', str(self.sym / 'libvulkan.so.1')], capture_output=True, text=True, check=True).stdout
        return re.search(r'Build ID: *([0-9a-f]+)', out).group(1)

    def test_build_id_of_the_run_must_match_the_symbols(self):
        a = self.off['aco_live_var_analysis']
        sample = pc_line(1000, '7f01', 66, 30, f'libvulkan.so.1+{a + 8:#x}')
        module = '[900 ms] ps5wl-compositor: census: module name=libvulkan.so.1 base=0x4000000 end=0x5000000 build_id=%s'
        rc, out = self.run_tool([module % self.build_id(), sample])
        self.assertEqual(rc, 0)                                    # the run is the build the symbols are from
        self.assertNotIn('MISMATCH', self.err)
        self.assertIn('aco_live_var_analysis', out)
        rc, out = self.run_tool([module % ('ab' * 20), sample])
        self.assertEqual(rc, 2)                                    # another release's objects: refused, nothing attributed
        self.assertIn('BUILD MISMATCH libvulkan.so.1', self.err)
        self.assertNotIn('aco_live_var_analysis', out)
        rc, out = self.run_tool([module % ('ab' * 20), sample], '--force')
        self.assertEqual(rc, 0)
        self.assertIn('BUILD MISMATCH', self.err)
        self.assertIn('aco_live_var_analysis', out)

    def test_log_without_build_ids_is_read_with_a_note(self):
        a = self.off['aco_live_var_analysis']
        rc, out = self.run_tool([pc_line(1000, '7f01', 66, 30, f'libvulkan.so.1+{a + 8:#x}')])
        self.assertEqual(rc, 0)
        self.assertIn('names no build id for libvulkan.so.1', self.err)
        rc, out = self.run_tool(['[900 ms] ps5wl-compositor: census: module name=libvulkan.so.1 base=0x4000000 end=0x5000000 build_id=-',
                                 pc_line(1000, '7f01', 66, 30, f'libvulkan.so.1+{a + 8:#x}')])
        self.assertEqual(rc, 0)
        self.assertIn('names no build id', self.err)


MUTANTS = {
    'symbol-after-its-end': ("i = bisect.bisect_right(self.addrs, offset) - 1", "i = bisect.bisect_right(self.addrs, offset)"),
    'wait-not-attributed': ("if is_wait(leaf):", "if False:"),
    'ring-class-ignored': ("if (a.ring_class == 'compile' and (cap is None or cap >= 65536))", "if (False and (cap is None or cap >= 65536))"),
    'window-ignored': ("a.from_ms <= int(m.group(1)) <= a.to_ms", "True"),
    'build-id-mismatch-undetected': ("if have and have != ran:", "if False:"),
    'build-id-mismatch-not-refused': ("            return 2\n    print(f'{len(samples)} bins", "            pass\n    print(f'{len(samples)} bins"),
    'no-samples-ok': ("        print('no `gpud venus pc` lines in the window')\n        return 1", "        print('no `gpud venus pc` lines in the window')\n        return 0"),
    'between-not-named': ("if op == BETWEEN else ops.get", "if False else ops.get"),
}


def main():
    if '--mutants' not in sys.argv:
        unittest.main(argv=[sys.argv[0]])
        return
    survived = []
    text = TOOL.read_text()
    with tempfile.TemporaryDirectory(prefix='hl-pcreadout-mut-') as d:
        for name, (old, new) in MUTANTS.items():
            assert old in text, name
            path = Path(d) / f'{name}.py'
            path.write_text(text.replace(old, new, 1))
            Readout.tool = path
            suite = unittest.defaultTestLoader.loadTestsFromTestCase(Readout)
            result = unittest.TextTestRunner(stream=open(os.devnull, 'w')).run(suite)
            print(('killed   ' if not result.wasSuccessful() else 'SURVIVED ') + name)
            if result.wasSuccessful():
                survived.append(name)
    sys.exit(1 if survived else 0)


if __name__ == '__main__':
    main()
