/* Raw vtest probe of gpud's virgl capset: video memory / meminfo bits as the guest's Mesa sees them.
 * cc -I<virglrenderer>/src capsprobe.c -o capsprobe ; capsprobe <vtest socket> */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include "virgl_hw.h"

static void put(int fd, uint32_t cmd, const void *w, uint32_t words) {
	uint32_t h[2] = { words, cmd };
	write(fd, h, 8);
	if (words) write(fd, w, words * 4);
}
static void get(int fd, void *p, size_t n) {
	char *c = p;
	while (n) { ssize_t r = read(fd, c, n); if (r <= 0) { perror("read"); exit(1); } c += r; n -= (size_t)r; }
}
int main(int argc, char **argv) {
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un un = { .sun_family = AF_UNIX };
	snprintf(un.sun_path, sizeof(un.sun_path), "%s", argv[1]);
	if (connect(fd, (void *)&un, sizeof(un))) { perror("connect"); return 1; }
	{ uint32_t hh[2] = { 10, 8 }; write(fd, hh, 8); write(fd, "capsprobe", 10); } /* CREATE_RENDERER: length in bytes */
	uint32_t v = 4; put(fd, 11, &v, 1);
	uint32_t h[2], r; get(fd, h, 8); get(fd, &r, 4);
	uint32_t id = argc > 2 ? (uint32_t)atoi(argv[2]) : 2;
	put(fd, 17, &id, 1);                              /* CONTEXT_INIT */
	uint32_t w[2] = { id, 0 };
	put(fd, 16, w, 2);                                /* GET_CAPSET */
	get(fd, h, 8);
	uint32_t valid; get(fd, &valid, 4);
	uint32_t words = h[0] - 1;
	union virgl_caps *caps = calloc(1, words * 4 + 64);
	get(fd, caps, words * 4);
	printf("capset %u valid=%u bytes=%u max_version=%u glsl=%u\n", id, valid, words * 4, caps->max_version, caps->v1.glsl_level);
	printf("renderer=%.64s\n", caps->v2.renderer);
	printf("capability_bits_v2=0x%x VIDEO_MEMORY=%u MEMINFO=%u max_video_memory=%u\n", caps->v2.capability_bits_v2,
	       !!(caps->v2.capability_bits_v2 & VIRGL_CAP_V2_VIDEO_MEMORY), !!(caps->v2.capability_bits_v2 & VIRGL_CAP_V2_MEMINFO), caps->v2.max_video_memory);
	return 0;
}
