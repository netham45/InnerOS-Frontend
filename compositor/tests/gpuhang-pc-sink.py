#!/usr/bin/env python3
"""The compositor's hang-capture code dump (session_ps5.c core_gpuhang_pc_code) against real memory: the block is cut out of the source and compiled with a ps5log stub.

A capture's `ps5: gpuhang wave ... pc=0x<pc>` lines make it copy the 0x400-byte window around each distinct PC through a pipe and log it raw (`pf core gc pc=... window=...`, then
`pf core gc pc +<dword> <hex>...`); a window whose start is not mapped falls back to the PC's own block; a PC nobody can read says so; lines that are not capture lines do nothing; a
new capture (`regs n=`) starts the windows over.  Run from the frontend root: python3 compositor/tests/gpuhang-pc-sink.py [--cc cc]"""
import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

HARNESS = r'''
#define _GNU_SOURCE
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "gpuhang_pc.h"
#define PS5WL_PF 1
static char logbuf[1 << 16];
static void ps5log(const char *fmt, ...) {
	va_list ap;
	size_t n = strlen(logbuf);
	va_start(ap, fmt);
	vsnprintf(logbuf + n, sizeof(logbuf) - n - 2, fmt, ap);
	va_end(ap);
	strcat(logbuf, "\n");
}
@BLOCK@
static unsigned count(const char *needle) {
	unsigned n = 0;
	for (const char *p = logbuf; (p = strstr(p, needle)); p += strlen(needle)) n++;
	return n;
}
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s (line %d)\n%s", #c, __LINE__, logbuf); exit(1); } } while (0)
int main(void) {
	const size_t page = (size_t)sysconf(_SC_PAGESIZE);
	uint8_t *m = mmap(NULL, 4 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(m != MAP_FAILED);
	for (size_t i = 0; i < 4 * page; i += 4) { uint32_t v = 0xbf800000u | (uint32_t)(i / 4 & 0xffff); memcpy(m + i, &v, 4); }
	CHECK(mprotect(m + 3 * page, page, PROT_NONE) == 0);                       /* the last page is unmapped for reads */
	const uint64_t at = (uint64_t)(uintptr_t)m;
	char line[512];

	/* lines that are not wave lines of a capture do nothing */
	core_gpuhang_pc_code("pf core gc k=1 mmio=1");
	core_gpuhang_pc_code("ps5: gpuhang recover n=1 vmid=1");
	core_gpuhang_pc_code("ps5: gpuhang sgpr se=0 sa=0 inst=0 w=0 s0=1 s1=2");
	CHECK(logbuf[0] == 0);

	core_gpuhang_pc_code("ps5: gpuhang regs n=1 unchanged_ms=1500 grbm=a0407028");
	snprintf(line, sizeof(line), "ps5: gpuhang wave se=0 sa=0 inst=9 w=3 status=10440 pc=0x%llx exec=ffffffff hw1=903", (unsigned long long)(at + page + 0x14));
	core_gpuhang_pc_code(line);                                                  /* window = block - 0x100 .. +0x400, all mapped */
	CHECK(count("pf core gc pc=") == 1 && count("dwords=256 lines=3 of 88 dwords each") == 1 && count("hang=1") == 1);
	CHECK(count("pf core gc pc +0 ") == 1 && count("pf core gc pc +88 ") == 1 && count("pf core gc pc +176 ") == 1);
	{
		char want[64];
		snprintf(want, sizeof(want), "window=0x%llx+0x400", (unsigned long long)(at + page - 0x100));
		CHECK(strstr(logbuf, want) != NULL);
		/* the first dword of the window is dword (page - 0x100) / 4 of the pattern */
		snprintf(want, sizeof(want), "pf core gc pc +0 %08x ", 0xbf800000u | (uint32_t)(((page - 0x100) / 4) & 0xffff));
		CHECK(strstr(logbuf, want) != NULL);
	}
	snprintf(line, sizeof(line), "ps5: gpuhang wave se=1 sa=0 inst=2 w=1 status=10440 pc=0x%llx exec=ffffffff", (unsigned long long)(at + page + 0x40));
	core_gpuhang_pc_code(line);                                                  /* inside the first window: nothing new */
	CHECK(count("pf core gc pc=") == 1);

	/* a window that runs into the unmapped page: the blocks up to the page are kept */
	logbuf[0] = 0;
	core_gpuhang_pc_code("ps5: gpuhang regs n=2 unchanged_ms=1500 grbm=a0407028");
	snprintf(line, sizeof(line), "ps5: gpuhang wave se=0 sa=0 inst=1 w=0 status=10440 pc=0x%llx exec=ffffffff", (unsigned long long)(at + 3 * page - 0x20));
	core_gpuhang_pc_code(line);
	CHECK(count("pf core gc pc=") == 1 && count("hang=2") == 1 && count("dwords=128 lines=2 of 88") == 1 && count("the code could not be read") == 0);

	/* a PC deep in the unmapped page: reported, nothing logged raw */
	logbuf[0] = 0;
	snprintf(line, sizeof(line), "ps5: gpuhang wave se=0 sa=0 inst=1 w=1 status=10440 pc=0x%llx exec=ffffffff", (unsigned long long)(at + 3 * page + 0x600));
	core_gpuhang_pc_code(line);
	CHECK(count("the code could not be read") == 1 && count("pf core gc pc +") == 0);

	/* a new capture starts the windows over: the first PC is dumped again */
	logbuf[0] = 0;
	core_gpuhang_pc_code("ps5: gpuhang regs n=3 unchanged_ms=1500 grbm=a0407028");
	snprintf(line, sizeof(line), "ps5: gpuhang wave se=0 sa=0 inst=9 w=3 status=10440 pc=0x%llx exec=ffffffff", (unsigned long long)(at + page + 0x14));
	core_gpuhang_pc_code(line);
	CHECK(count("hang=3") == 1 && count("pf core gc pc +") == 3);

	/* the window's start in an unmapped page (the PC is near the start of its arena): the leading block is skipped, the window starts at the first readable one */
	logbuf[0] = 0;
	CHECK(mprotect(m, page, PROT_NONE) == 0);
	core_gpuhang_pc_code("ps5: gpuhang regs n=4 unchanged_ms=1500 grbm=a0407028");
	snprintf(line, sizeof(line), "ps5: gpuhang wave se=0 sa=0 inst=9 w=3 status=10440 pc=0x%llx exec=ffffffff", (unsigned long long)(at + page + 0x14));
	core_gpuhang_pc_code(line);
	{
		char want[64];
		snprintf(want, sizeof(want), "window=0x%llx+0x300", (unsigned long long)(at + page));
		CHECK(strstr(logbuf, want) != NULL && count("dwords=192 lines=3 of 88") == 1);
	}
	printf("gpuhang-pc-sink ok\n");
	return 0;
}
'''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--cc', default='cc')
    ap.add_argument('--src', default=str(ROOT / 'compositor/src/session_ps5.c'))
    args = ap.parse_args()
    text = Path(args.src).read_text()
    m = re.search(r'#if PS5WL_PF\n/\* The code around the PC of every live wave.*?\n#else\nstatic void core_gpuhang_pc_code', text, re.S)
    if m is None:
        print('FAIL: core_gpuhang_pc_code block not found')
        return 1
    block = m.group(0)[len('#if PS5WL_PF\n'):-len('\n#else\nstatic void core_gpuhang_pc_code')]
    with tempfile.TemporaryDirectory(prefix='ghpc-') as tmp:
        src = Path(tmp) / 't.c'
        exe = Path(tmp) / 't'
        src.write_text(HARNESS.replace('@BLOCK@', block))
        subprocess.run([args.cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-I', str(ROOT / 'compositor/src'), str(src), '-o', str(exe), '-lpthread'], check=True, timeout=120)
        run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        sys.stdout.write(run.stdout)
        sys.stderr.write(run.stderr)
        return run.returncode


if __name__ == '__main__':
    sys.exit(main())
