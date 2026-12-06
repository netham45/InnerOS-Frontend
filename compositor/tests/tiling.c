#include "video_mode.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
static void check_mode(unsigned width, unsigned height, size_t bytes, size_t aligned) {
 const struct ps5_video_resolution_status status = {
  .full_width = width, .full_height = height,
  .pane_width = 1920, .pane_height = 1080, .refresh_rate = 3,
 };
 const struct ps5_video_mode mode = ps5_video_mode_from_status(0, &status);
 assert((unsigned)mode.width == width && (unsigned)mode.height == height);
 assert(mode.refresh_mhz == 59940 && mode.buffer_bytes == aligned);
 assert(PS5_TILE_EXTENT(width, height) == bytes);
 unsigned char *seen = calloc(bytes / 4, 1); assert(seen);
 unsigned max = 0;
 for (unsigned y = 0; y < height; ++y) for (unsigned x = 0; x < width; ++x) {
  unsigned column = (x / 512) * 65536 + tile_offset(x % 512, 0);
  unsigned index = (y / 128) * (128 * width) + (column ^ tile_offset(0, y % 128));
  assert(index < bytes / 4); assert(!seen[index]); seen[index] = 1;
  if (index > max) max = index;
 }
 printf("PASS %ux%u unique tiled pixel addresses; maximum byte end=%u SDL extent=%zu aligned=%zu\n",
  width, height, (max + 1) * 4, bytes, aligned);
 free(seen);
}

int main(void) {
 check_mode(1280, 720, 4063232, 4194304);
 check_mode(1920, 1080, 8912896, 10485760);
 check_mode(2560, 1440, 15728640, 16777216);
 check_mode(3840, 2160, 33554432, 33554432);

 struct ps5_video_resolution_status status = {
  .full_width = 3840, .full_height = 2160, .refresh_rate = 13,
 };
 struct ps5_video_mode mode = ps5_video_mode_from_status(0, &status);
 assert(mode.width == 3840 && mode.height == 2160 && mode.refresh_mhz == 119880);
 assert(ps5_video_period_ns(mode.refresh_mhz) == 8341675);
 mode = ps5_video_mode_from_status(-1, &status);
 assert(mode.width == 1920 && mode.height == 1080 && mode.refresh_mhz == 60000);
 status = (struct ps5_video_resolution_status){0};
 mode = ps5_video_mode_from_status(0, &status);
 assert(mode.width == 1920 && mode.height == 1080 && mode.refresh_mhz == 60000);
 return 0;
}
