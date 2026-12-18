/* Prints one guest script of guest_sampler.h to stdout, built with GS_PROC / GS_SYS / GS_BIN / GS_KMSG pointing into a fixture tree (guest-sampler.sh).
 *   sample-awk  the periodic sampler's awk program      sample-files  its operands, one per line
 *   gpu-stall   the GPU stall snapshot                   soft-render   the soft-renderer scan       deep   stage G of the deep snapshot
 *   procmem     the per-process memory scan                memclass    the memory-class scan (smaps classes, zswap) */
#include <stdio.h>
#include <string.h>

#include "../src/guest_sampler.h"

int main(int argc, char **argv) {
	if (argc != 2) return 2;
	if (!strcmp(argv[1], "sample-awk")) fputs(GS_SAMPLE_AWK, stdout);
	else if (!strcmp(argv[1], "sample-files")) {
		static const char files[] = GS_SAMPLE_FILES;
		for (const char *p = files; p < files + sizeof(files) - 1; p += strlen(p) + 1) puts(p);
	} else if (!strcmp(argv[1], "gpu-stall")) fputs(GS_GPU_STALL_SH, stdout);
	else if (!strcmp(argv[1], "soft-render")) fputs(GS_SOFT_RENDER_SH, stdout);
	else if (!strcmp(argv[1], "procmem")) fputs(GS_PROCMEM_SH, stdout);
	else if (!strcmp(argv[1], "memclass")) fputs(GS_MEMCLASS_SH, stdout);
	else if (!strcmp(argv[1], "deep")) fputs("id=7; why='test';\n" GS_DEEP_SH, stdout);
	else return 2;
	return 0;
}
