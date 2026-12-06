#ifndef PS5WL_VIDEO_MODE_H
#define PS5WL_VIDEO_MODE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "tiling.h"

/* sceVideoOutGetResolutionStatus, measured on PS5 firmware 11.60/13.40
 * (AnyPS5 docs/dev/debt/libSceVideoOut.md). The rate is a selector, not Hz. */
struct ps5_video_resolution_status {
 uint32_t full_width, full_height, pane_width, pane_height;
 uint64_t refresh_rate;
 float screen_size_inch;
 uint16_t flags, reserved0;
 uint32_t reserved1[3];
};
_Static_assert(sizeof(struct ps5_video_resolution_status) == 48, "PS5 resolution status ABI");
_Static_assert(offsetof(struct ps5_video_resolution_status, refresh_rate) == 16, "PS5 refresh selector ABI");

#define PS5_SCANOUT_ALIGNMENT (2u * 1024 * 1024)

struct ps5_video_mode {
 int width, height, refresh_mhz;
 size_t buffer_bytes;
};

static inline struct ps5_video_mode ps5_video_mode_from_status(int rc,
 const struct ps5_video_resolution_status *status) {
 int width = 1920, height = 1080, refresh = 60000;
 if (!rc) {
  const uint32_t w = status->full_width, h = status->full_height;
  // The PS5's HDMI modes; these widths all meet the scanout tile pitch alignment.
  if ((w == 1280 && h == 720) || (w == 1920 && h == 1080) ||
      (w == 2560 && h == 1440) || (w == 3840 && h == 2160)) {
   width = (int)w;
   height = (int)h;
  }
  /* libSceVideoOut's refresh tokens, as decoded in EVO-PLAYER-PS5
   * docs/hardware/refresh-rate-modes.md. Unknown/unspecified stays nominal 60. */
  switch (status->refresh_rate) {
  case 1: refresh = 23976; break;
  case 2: refresh = 50000; break;
  case 3: refresh = 59940; break;
  case 4: refresh = 24000; break;
  case 6: refresh = 29970; break;
  case 13: refresh = 119880; break;
  }
 }
 const size_t bytes = PS5_TILE_EXTENT((unsigned)width, (unsigned)height);
 return (struct ps5_video_mode){width, height, refresh,
  (bytes + PS5_SCANOUT_ALIGNMENT - 1) & ~(size_t)(PS5_SCANOUT_ALIGNMENT - 1)};
}

static inline uint32_t ps5_video_period_ns(int refresh_mhz) {
 return (1000000000000ull + refresh_mhz / 2) / refresh_mhz;
}

#endif
