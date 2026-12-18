/* The shader code behind a GPU hang's wave PCs.
 *
 * The core's hang capture (`ps5: gpuhang regs n=<hang> ...`, then one `ps5: gpuhang wave ... pc=0x<pc> ...` line per live wave) names the program counter of every wave that is stuck,
 * and nothing in the logs says which shader that is: the RADV stall dump (Mesa 0099) dumps the code of the dispatches the command stream has not reached, which are not the shaders
 * that are running (collect-pf95b BL4 1901 s: 21 compute waves spinning at 0x2f1098914 .. 0x2f10e5720, the dump showing four other shaders at 0x2f1db....).  The shaders live in
 * RADV's arenas, mapped at their GPU address in this process, so the compositor copies the code around each distinct PC when the line goes by (session_ps5.c, a pipe so an unmapped
 * page is an EFAULT) and logs it raw for offline disassembly.
 *
 * This is only the line parsing and the window bookkeeping, so it can be tested on a host. */
#ifndef PS5WL_GPUHANG_PC_H
#define PS5WL_GPUHANG_PC_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* A window is the 0x400 bytes starting 0x100 below the 256-byte block of the PC: a loop a few instructions long and what surrounds it. At most 8 per hang. */
#define GH_PC_WINDOW_BYTES 0x400u
#define GH_PC_WINDOW_BELOW 0x100u
#define GH_PC_MAX_WINDOWS 8u

struct gh_pc_plan {
	unsigned hang;
	unsigned count;
	uint64_t base[GH_PC_MAX_WINDOWS];
};

/* `ps5: gpuhang regs n=<n> unchanged_ms=...`: a new capture, the windows start over. 1 when the line is one. */
static inline int gh_pc_hang_line(const char *text, unsigned *hang) {
	unsigned n = 0;
	if (strncmp(text, "ps5: gpuhang regs n=", 20) != 0 || sscanf(text + 20, "%u unchanged_ms=", &n) != 1)
		return 0;
	*hang = n;
	return 1;
}

/* `ps5: gpuhang wave se=.. sa=.. inst=.. w=.. status=.. pc=0x<pc> exec=...`: the PC. 1 when the line is one. */
static inline int gh_pc_wave_line(const char *text, uint64_t *pc) {
	unsigned long long v = 0;
	const char *at;
	if (strncmp(text, "ps5: gpuhang wave ", 18) != 0 || (at = strstr(text, " pc=0x")) == NULL || sscanf(at, " pc=0x%llx", &v) != 1 || v == 0)
		return 0;
	*pc = (uint64_t)v;
	return 1;
}

static inline void gh_pc_reset(struct gh_pc_plan *plan, unsigned hang) {
	plan->hang = hang;
	plan->count = 0;
}

/* The PC needs a window of its own: no window of this hang covers it and there is room. The window's base goes to *base. 0 when it is covered, or the hang's windows are used up. */
static inline int gh_pc_window(struct gh_pc_plan *plan, uint64_t pc, uint64_t *base) {
	for (unsigned i = 0; i < plan->count; i++)
		if (pc >= plan->base[i] && pc < plan->base[i] + GH_PC_WINDOW_BYTES)
			return 0;
	if (plan->count >= GH_PC_MAX_WINDOWS)
		return 0;
	const uint64_t block = pc & ~(uint64_t)0xff;
	*base = block >= GH_PC_WINDOW_BELOW ? block - GH_PC_WINDOW_BELOW : 0;
	plan->base[plan->count++] = *base;
	return 1;
}

#endif
