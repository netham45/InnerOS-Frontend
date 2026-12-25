/* Asking VideoOut for 119.88 Hz (src/backend/ps5/video_mode.h, ps5_video_rate_ask) against displays as consoles have shown them. */
#undef NDEBUG
#include "video_mode.h"
#include <assert.h>
#include <stdio.h>

struct tv {
 uint32_t res60, res120;         /* what the console sends at each rate: PS5_OUTPUT_2160P or lower */
 int supported, refuse;          /* IsOutputSupported's answer for 119.88 Hz; ConfigureOutput's error */
 bool stays_60, no_vblank;       /* the call succeeds but the refresh stays; a vblank wait fails */
 bool at_120;
 unsigned switches;
};
static int supported(void *c, uint64_t mode) { assert(mode == PS5_OUTPUT_MODE_119_88); return ((struct tv *)c)->supported; }
static int configure(void *c, uint64_t mode) {
 struct tv *tv = c;
 const bool to_120 = mode == PS5_OUTPUT_MODE_119_88;
 assert(to_120 || mode == PS5_OUTPUT_MODE_DEFAULT);
 if (to_120 && tv->refuse) return tv->refuse;
 tv->switches += tv->at_120 != to_120;
 tv->at_120 = to_120;
 return 0;
}
static uint64_t vblank_ns(void *c) { const struct tv *tv = c; return tv->no_vblank ? 0 : tv->at_120 && !tv->stays_60 ? 8341600 : 16683300; }
static uint32_t resolution(void *c) { const struct tv *tv = c; return tv->at_120 ? tv->res120 : tv->res60; }
static const struct ps5_video_rate_ops ops = { supported, configure, vblank_ns, resolution };

static int ask(struct tv *tv, bool sink_2160p) {
 return ps5_video_rate_ask(&ops, tv, tv->at_120 ? 119880 : 59940, sink_2160p).refresh_mhz;
}

int main(void) {
 struct tv tv = { .res60 = 2, .res120 = 2, .supported = 1 };       /* HDMI 2.1: 2160p at both */
 assert(ask(&tv, true) == 119880 && tv.at_120 && tv.switches == 1);
 assert(ask(&tv, true) == 119880 && tv.switches == 1);             /* asked again: nothing changes on the screen */

 tv = (struct tv){ .res60 = 1, .res120 = 1, .supported = 1, .at_120 = true };      /* a 1440p monitor, switched when the title started */
 assert(ask(&tv, false) == 119880 && tv.at_120 && !tv.switches);

 tv = (struct tv){ .res60 = 2, .supported = 0 };                   /* no 120 Hz: untouched */
 assert(ask(&tv, true) == 59940 && !tv.switches);
 tv = (struct tv){ .res60 = 2, .supported = (int)0x80290001 };
 assert(ask(&tv, true) == 59940 && !tv.switches);
 tv = (struct tv){ .res60 = 2, .res120 = 2, .supported = 1, .refuse = (int)0x80290016 };   /* the title doesn't declare it */
 const struct ps5_video_rate refused = ps5_video_rate_ask(&ops, &tv, 59940, true);
 assert(refused.refresh_mhz == 59940 && refused.supported == 1 && refused.configured == (int)0x80290016 && !tv.switches);

 tv = (struct tv){ .res60 = 2, .res120 = 1, .supported = 1 };      /* 2160p60 or 1080p120: 2160p */
 assert(ask(&tv, true) == 59940 && !tv.at_120);
 tv = (struct tv){ .res60 = 2, .res120 = 1, .supported = 1, .at_120 = true };      /* the same, already lowered when the title started */
 assert(ask(&tv, true) == 59940 && !tv.at_120);
 tv = (struct tv){ .res60 = 1, .res120 = 1, .supported = 1, .at_120 = true };      /* a 2160p TV on a console set to 1080p */
 assert(ask(&tv, true) == 119880 && tv.at_120);

 tv = (struct tv){ .res60 = 2, .res120 = 2, .supported = 1, .stays_60 = true };
 assert(ask(&tv, true) == 59940 && !tv.at_120);
 tv = (struct tv){ .res60 = 2, .res120 = 2, .supported = 1, .no_vblank = true };
 assert(ask(&tv, true) == 59940 && !tv.at_120);
 puts("video mode: PASS");
 return 0;
}
