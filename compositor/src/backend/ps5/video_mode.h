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

/* sceVideoOutGetOutputStatus (EVO-PLAYER-PS5 media/src/evo_agc_runtime.c). resolution: 2 while the console sends 3840x2160. The resolution
 * status above names 3840x2160 also while the TV gets 1080p. */
struct ps5_video_output_status {
 uint32_t resolution, dynamic_range;
 uint64_t refresh_rate, flags, reserved[3];
};
_Static_assert(sizeof(struct ps5_video_output_status) == 48, "PS5 output status ABI");
#define PS5_OUTPUT_2160P 2u

/* sceVideoOutConfigureOutput's modes. Any other is refused to a game (EVO-PLAYER-PS5 docs/hardware/refresh-rate-modes.md), and 119.88 Hz to a
 * title whose param.json lacks attribute3 0x40 (0x80290016). */
#define PS5_OUTPUT_MODE_DEFAULT 1u
#define PS5_OUTPUT_MODE_119_88 15u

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

struct ps5_video_rate_ops {
 int (*supported)(void *ctx, uint64_t mode);      /* 1: the display takes it, 0: not at the console's present output, <0: error */
 int (*configure)(void *ctx, uint64_t mode);      /* 0: done */
 uint64_t (*vblank_ns)(void *ctx);                /* the measured refresh period, 0: unknown */
 uint32_t (*resolution)(void *ctx);               /* ps5_video_output_status.resolution, 0: unknown */
};
struct ps5_video_rate {
 int refresh_mhz;
 int supported, configured;                       /* what VideoOut answered for 119.88 Hz; configured: 0 also when it wasn't asked */
};

/* Asks for 119.88 Hz and returns the rate the display then runs at. running_mhz: the rate now; the console switches to 119.88 Hz on its own when
 * a title that declares it starts. 2160p goes before 120 Hz: a display that has 120 Hz only below 2160p stays at (goes back to) 2160p.
 * sink_2160p: the display has a 2160p mode, so a lower resolution at 119.88 Hz may be the price of that rate. */
static inline struct ps5_video_rate ps5_video_rate_ask(const struct ps5_video_rate_ops *ops, void *ctx, int running_mhz, bool sink_2160p) {
 struct ps5_video_rate r = { .refresh_mhz = running_mhz };
 r.supported = ops->supported(ctx, PS5_OUTPUT_MODE_119_88);
 if (r.supported <= 0) return r;
 const uint32_t before = ops->resolution(ctx);
 r.configured = ops->configure(ctx, PS5_OUTPUT_MODE_119_88);
 if (r.configured) return r;
 /* The call can succeed while the display goes on at 60 Hz (PS5_Vulkan R31): only the measured period counts. */
 const uint64_t period = ops->vblank_ns(ctx);
 bool keep = period && period <= 12500000u;
 const uint32_t after = ops->resolution(ctx);
 if (keep && after && after != PS5_OUTPUT_2160P) {
  if (before == PS5_OUTPUT_2160P) keep = false;
  else if (running_mhz == 119880 && sink_2160p && !ops->configure(ctx, PS5_OUTPUT_MODE_DEFAULT))
   keep = ops->resolution(ctx) != PS5_OUTPUT_2160P && !ops->configure(ctx, PS5_OUTPUT_MODE_119_88);
 }
 if (keep) {
  r.refresh_mhz = 119880;
 } else {
  (void)ops->configure(ctx, PS5_OUTPUT_MODE_DEFAULT);
  if (running_mhz == 119880) r.refresh_mhz = 59940;
 }
 return r;
}

static inline uint32_t ps5_video_period_ns(int refresh_mhz) {
 return (1000000000000ull + refresh_mhz / 2) / refresh_mhz;
}

#endif
