/* VideoOut format 0x8000000022000000 scans out byte-ordered R,G,B,X.
 * wlroots' XRGB8888 source is byte-ordered B,G,R,X on little-endian PS5.
 * XBGR8888 is the DRM/Vulkan target that matches VideoOut; only CPU sources
 * still in XRGB and the debug PNG capture need this reversible conversion. */
#ifndef PS5WL_PS5_COLOR_H
#define PS5WL_PS5_COLOR_H

#include <stdint.h>

static inline uint32_t ps5_videoout_swap_red_blue(uint32_t pixel) {
	return (pixel & UINT32_C(0xff00ff00)) |
		((pixel & UINT32_C(0x000000ff)) << 16) |
		((pixel & UINT32_C(0x00ff0000)) >> 16);
}

#endif
