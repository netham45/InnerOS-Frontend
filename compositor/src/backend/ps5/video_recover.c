#include "video_recover.h"

#include <stdio.h>

static void say(const struct ps5_video_ops *ops, void *ctx, const char *fmt, int a, int b) {
 char line[160];
 snprintf(line, sizeof(line), fmt, a, b);
 ops->log(ctx, line);
}

enum ps5_video_check ps5_video_check(const struct ps5_video_ops *ops, void *ctx, int video) {
 if (ops->foreground(ctx) == 0) return PS5_VIDEO_NOT_FOREGROUND;
 if (video < 0) return PS5_VIDEO_DEAD;
 return ops->probe(ctx, video) ? PS5_VIDEO_DEAD : PS5_VIDEO_ALIVE;
}

static enum ps5_video_step failed(struct ps5_video_recovery *r, const struct ps5_video_ops *ops, void *ctx,
 const char *what, int rc) {
 char line[160];
 ++r->failures;
 snprintf(line, sizeof(line), "VideoOut recovery: %s rc=%#x (failure %u/%d)", what, (unsigned)rc, r->failures,
  PS5_VIDEO_MAX_FAILURES);
 ops->log(ctx, line);
 return r->failures >= PS5_VIDEO_MAX_FAILURES ? PS5_VIDEO_FATAL : PS5_VIDEO_RETRY;
}

enum ps5_video_step ps5_video_recover_step(struct ps5_video_recovery *r, const struct ps5_video_ops *ops, void *ctx,
 uint64_t now_ms, int *video) {
 if (!r->active) {
  r->active = true; r->began_ms = now_ms; r->last_wait_log_ms = 0;
  say(ops, ctx, "VideoOut recovery: begin (old handle=%d, consecutive failures=%d)", *video, (int)r->failures);
 }
 if (r->failures >= PS5_VIDEO_MAX_FAILURES) return PS5_VIDEO_FATAL;
 const int fg = ops->foreground(ctx);
 r->waiting_foreground = fg == 0 || (fg < 0 && now_ms - r->began_ms < PS5_VIDEO_UNKNOWN_FOREGROUND_MS);
 if (r->waiting_foreground) {
  if (!r->last_wait_log_ms || now_ms - r->last_wait_log_ms >= 5000) {
   say(ops, ctx, fg == 0 ? "VideoOut recovery: waiting, another BigApp is in the foreground (%d ms)" :
    "VideoOut recovery: waiting, foreground ownership unknown (%d ms)", (int)(now_ms - r->began_ms), 0);
   r->last_wait_log_ms = now_ms ? now_ms : 1;
  }
  return PS5_VIDEO_RETRY;
 }
 if (*video >= 0) {
  const int rc = ops->close(ctx, *video);
  say(ops, ctx, "VideoOut recovery: closed old handle=%d rc=%#x", *video, rc);
  *video = -1;
 }
 const int fresh = ops->open(ctx);
 if (fresh < 0) return failed(r, ops, ctx, "open", fresh);
 const char *what = NULL; int rc;
 if ((rc = ops->add_flip_event(ctx, fresh))) what = "AddFlipEvent";
 else if ((rc = ops->set_flip_rate(ctx, fresh))) what = "SetFlipRate";
 else if ((rc = ops->register_buffers(ctx, fresh))) what = "RegisterBuffers2";
 if (what) {
  ops->close(ctx, fresh);
  return failed(r, ops, ctx, what, rc);
 }
 *video = fresh;
 r->active = false;
 r->waiting_foreground = false;
 ++r->recoveries;
 r->unconfirmed = true;
 say(ops, ctx, "VideoOut recovery: done, handle=%d (recoveries=%d)", fresh, (int)r->recoveries);
 return PS5_VIDEO_RECOVERED;
}

unsigned ps5_video_retry_delay_ms(const struct ps5_video_recovery *r) {
 if (r->waiting_foreground) return 500;
 const unsigned ms = 250u * (r->failures ? r->failures : 1);
 return ms > 2000 ? 2000 : ms;
}

void ps5_video_recovery_confirmed(struct ps5_video_recovery *r) {
 r->failures = 0;
 r->unconfirmed = false;
}

void ps5_video_recovery_note_failure(struct ps5_video_recovery *r) {
 if (r->unconfirmed) ++r->failures;
}
