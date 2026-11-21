#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "../src/backend/ps5/color.h"

int main(void) {
	/* DRM XRGB on little-endian PS5 is B,G,R,X bytes; the VideoOut
	 * attribute scans out R,G,B,X. PNG capture must invert the mapping. */
	const uint32_t xrgb[] = { UINT32_C(0xffff0000), UINT32_C(0xff00ff00),
		UINT32_C(0xff0000ff), UINT32_C(0xff123456) };
	const uint32_t video[] = { UINT32_C(0xff0000ff), UINT32_C(0xff00ff00),
		UINT32_C(0xffff0000), UINT32_C(0xff563412) };
	for (size_t i = 0; i < sizeof(xrgb) / sizeof(xrgb[0]); i++) {
		assert(ps5_videoout_swap_red_blue(xrgb[i]) == video[i]);
		assert(ps5_videoout_swap_red_blue(video[i]) == xrgb[i]);
	}
	puts("scanout-color: VideoOut RGB, wlroots XRGB and PNG capture match");
	return 0;
}
