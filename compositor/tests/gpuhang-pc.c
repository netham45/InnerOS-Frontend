/* The GPU hang capture's wave lines (src/gpuhang_pc.h): which lines are parsed, and the code windows the PCs of one capture need. The sample lines are collect-pf95b's BL4 1901 s capture
 * (n=1: 21 compute waves over six shaders' worth of PCs, none of them in the shaders the RADV stall dump showed). */
#include "../src/gpuhang_pc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s (line %d)\n", #cond, __LINE__); failures++; } } while (0)

int main(void) {
	unsigned hang = 0;
	uint64_t pc = 0, base = 0;
	struct gh_pc_plan plan;

	CHECK(gh_pc_hang_line("ps5: gpuhang regs n=1 unchanged_ms=1500 grbm=a0407028 grbm2=52110008 grbm3=18000 se0=a000036 se1=a000036 se2=6 se3=6 spi_busy=6800200", &hang) && hang == 1);
	CHECK(gh_pc_hang_line("ps5: gpuhang regs n=12 unchanged_ms=1500 grbm=0", &hang) && hang == 12);
	CHECK(!gh_pc_hang_line("ps5: gpuhang regs cp_stat=94078600 cp_busy=448000", &hang));                          /* the other regs lines */
	CHECK(!gh_pc_hang_line("ps5: gpuhang regs mem ta=0 tcp=0", &hang));
	CHECK(!gh_pc_hang_line("ps5: gpuhang recover n=1 vmid=1 live_vmids=2 unchanged_ms=2000", &hang));
	CHECK(!gh_pc_hang_line("pf core gc k=1 regs n=1 unchanged_ms=1", &hang));

	CHECK(gh_pc_wave_line("ps5: gpuhang wave se=0 sa=0 inst=9 w=3 status=10440 pc=0x2f1098914 exec=ffffffff hw1=903 hw2=10d0006 trapsts=40000000 ib_sts=0 ib_dbg1=8 inst_dw0=4a020201 m0=10000", &pc) &&
		pc == 0x2f1098914ull);
	CHECK(!gh_pc_wave_line("ps5: gpuhang sgpr se=0 sa=0 inst=9 w=3 s0=ff2b7e0 s1=ff45 s2=40 s3=0 s4=1 s5=b s6=4 s7=1", &pc));
	CHECK(!gh_pc_wave_line("ps5: gpuhang wave se=0 sa=0 inst=9 w=3 status=10440 pc=0x0 exec=1", &pc));               /* no PC to look at */
	CHECK(!gh_pc_wave_line("ps5: gpuhang wave se=0 sa=0 inst=9 w=3 status=10440 exec=1", &pc));
	CHECK(!gh_pc_wave_line("guest-console: ps5: gpuhang wave se=0 pc=0x1234", &pc));                                 /* the prefix is exact: the compositor strips its own */

	/* the 21 PCs of that capture (twelve distinct): four windows, every other PC inside one */
	static const uint64_t pcs[] = {0x2f1098914, 0x2f1098914, 0x2f10e5700, 0x2f10988b8, 0x2f10e48f8, 0x2f10988bc, 0x2f10465f8, 0x2f10988b0, 0x2f1098964, 0x2f10988c0, 0x2f10e5720,
		0x2f10e49e4, 0x2f10e49ec, 0x2f10465f8, 0x2f10e5700};
	gh_pc_reset(&plan, 1);
	unsigned made = 0;
	for (unsigned i = 0; i < sizeof(pcs) / sizeof(pcs[0]); i++) {
		if (gh_pc_window(&plan, pcs[i], &base)) {
			made++;
			CHECK(pcs[i] >= base && pcs[i] < base + GH_PC_WINDOW_BYTES);
			CHECK(base % 0x100 == 0);
		}
	}
	CHECK(made == 4 && plan.count == 4);
	CHECK(plan.base[0] == 0x2f1098800ull && plan.base[1] == 0x2f10e5600ull && plan.base[2] == 0x2f10e4700ull && plan.base[3] == 0x2f1046400ull);
	CHECK(!gh_pc_window(&plan, 0x2f1098b00, &base) && plan.count == 4);                                              /* 0x2f1098b00 is inside the first window (0x2f1098800..0x2f1098c00) */

	/* a new capture starts over */
	gh_pc_reset(&plan, 2);
	CHECK(plan.count == 0 && gh_pc_window(&plan, 0x2f1098914, &base) && base == 0x2f1098800ull);

	/* at most GH_PC_MAX_WINDOWS per capture, then nothing more, however many distinct PCs */
	gh_pc_reset(&plan, 3);
	made = 0;
	for (unsigned i = 0; i < 40; i++)
		made += (unsigned)gh_pc_window(&plan, 0x2f0000000ull + (uint64_t)i * 0x10000, &base);
	CHECK(made == GH_PC_MAX_WINDOWS && plan.count == GH_PC_MAX_WINDOWS);

	/* a PC near zero does not underflow */
	gh_pc_reset(&plan, 4);
	CHECK(gh_pc_window(&plan, 0x80, &base) && base == 0);

	if (failures) {
		fprintf(stderr, "gpuhang-pc: %d failures\n", failures);
		return 1;
	}
	printf("gpuhang-pc ok\n");
	return 0;
}
