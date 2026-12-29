/* VideoOut backend. Tile addressing is an altered scalar implementation of
 * SDL release-2.30.x-ps5 src/video/ps5/SDL_ps5tilemap.c:45-70,
 * Copyright (C) 2026 John Törnblom. See LICENSE.SDL. */
#include "profile_stats.h"
#if PS5WL_PROFILE
#include "thread_profile.h"
#endif
#if defined(PS5WL_SESSION) && PS5WL_SESSION
#include "../../session_ops.h"
#endif
#include "ps5.h"
#include "display_id.h"
#include "guest_clock.h"
#include "ps5log.h"
#include "ps5wl_gpud.h"
#include "zc_scanout.h"
#include "power.h"
#include "color.h"
#include "flip_pacing.h"
#include "display_pipe.h"
#include "display_thread.h"
#include "direct_scanout.h"
#include "shown_pointer.h"
#include "render_wait.h"
#include "sysevent.h"
#include "video_recover.h"
#include "thread_priority.h"
#include "../../thread_hb.h"
#include <drm_fourcc.h>
#include <sys/event.h>
#include "video_mode.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#include <wlr/backend/interface.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/vulkan.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output_layer.h>
#include <wlr/util/box.h>
#ifndef PS5WL_FLIP_TIMING
#define PS5WL_FLIP_TIMING 0
#endif
#define PS5WL_IDLE_FLIP_LEAD_NS 4000000ull
#define BUFFER_COUNT 3
/* One dispatch-thread flight recorder for the output; no GPU readback, locks,
 * allocations or per-frame logging. The sampled pixels are VideoOut's already
 * CPU-mapped scanout, not a claim that every guest image was correct. */
#define FLIGHT_FRAMES 256
enum flight_kind { FLIGHT_COMMIT, FLIGHT_RENDER, FLIGHT_FLIP, FLIGHT_IDLE };
struct flight_frame {
 uint64_t when_ns, point, hash, flip;
 uint32_t commit, index;
 uint8_t kind, ok;
};

struct ps5_render_buffer {
 struct wlr_buffer base;
 struct ps5_backend *backend;
 unsigned index;
 bool created;
};
struct ps5_allocator {
 struct wlr_allocator base;
 struct ps5_backend *backend;
};
struct ps5_guest_ref { struct ps5_backend *backend; int i; };   /* a message to the display thread names a guest entry */
struct ps5_backend {
 struct wlr_backend base;
 struct wlr_output output;
 struct wl_display *display;
 struct wl_event_loop *loop;
 struct ps5_input *input;
 struct ps5_capture *capture;
 struct ps5_display *disp;              /* the display thread: SubmitFlip, idle flips, recovery, power, capture (display_thread.h) */
 struct wl_event_source *disp_source;   /* its completion eventfd, on the wlroots loop */
 int video;                             /* display thread once it runs */
 intptr_t physical;
 bool allocated, thread_started, pending, gpu;
 void *mapping;
 struct ps5_video_mode mode;
 size_t memory_size;
 uint32_t period_ns;
 /* The refresh rate the display runs at. The display thread asks for 119.88 Hz again when the display may have changed and writes it here;
  * wlroots' thread makes it the output's mode (rate_apply). */
 atomic_int refresh_mhz;
 int rate_supported;             /* display thread: what VideoOut last said, see video_rate_check */
 uint64_t rate_token;
 struct ps5_video_buffer buffers[BUFFER_COUNT];
 struct ps5_render_buffer render_buffers[BUFFER_COUNT];
 struct wlr_buffer *current_buffer, *pending_buffer;
 /* Direct scanout (direct_scanout.h): guest images registered with VideoOut and flipped themselves. A flip's buffer index below BUFFER_COUNT is one of ours,
  * BUFFER_COUNT + i is guest entry i. Each entry holds a lock on its buffer until the display thread has let its registration go. */
 struct ps5_direct direct;
 struct ps5_guest_ref guest_ref[PS5_VO_GUESTS];
 pthread_mutex_t guest_mutex;                     /* the display thread answered a registration */
 pthread_cond_t guest_answered;
 struct ps5_done_gate done_gate;
 unsigned render_index;          /* display thread: the last buffer of ours it flipped */
 bool render_unproven;           /* a render wait failed and none has completed since */
 bool snapshot_bgra;             /* display thread writes, capture thread reads: the captured picture's byte order and size */
 int snapshot_width, snapshot_height;
 /* The pointer, drawn into the picture on screen (shown_pointer.h). wlroots' thread moves it, the display thread draws it. */
 struct ps5_pointer pointer;
 atomic_bool pointer_posted;     /* a redraw is on its way to the display thread */
 struct kevent *queue;
 /* VideoOut recovery (video_recover.h), display thread. While the handle is down no flip is submitted: commits keep theirs queued,
  * and recovery resubmits it. */
 struct ps5_video_recovery recovery;
 struct ps5_sysevent_monitor *sysmon;
 uint64_t sysevent_seen;          /* sysmon generation already acted on */
 uint64_t next_stall_probe_ns;
 unsigned stall_reopens;          /* forced re-opens since the last completed flip */
 /* Host-memory render completion (render_wait.h): the dispatch thread submits, a worker waits, render_ready() flips and
  * reports the render done. renderer/render_done are set by ps5_backend_set_render. */
 struct ps5_render_wait *render_wait;
 struct wl_event_source *render_source;
 struct wlr_renderer *renderer;
 void (*render_done)(void *data, uint32_t commit_seq);
 void *render_done_data;
 bool flip_deferred;      /* the commit's flip waits for its render */
 bool done_outstanding;   /* a render-done report for the current commit has not been handled yet */
 unsigned done_seq;       /* the commit_seq that report is for */
 uint64_t pending_since_ns; /* when the flip/commit in flight was made (frame watchdog) */
 bool pending_stall_reported;
 void (*vblank_notify)(void *, uint64_t);
 void *vblank_notify_data;
#if PS5WL_PF
 uint32_t pf_flip_commit_seq; /* successful VideoOut submit, zero for idle/test */
 atomic_uint pf_flip_tid;     /* the flip waiter's pf thread id for the display thread's records */
#endif
#if PS5WL_FLIP_TIMING
 struct ps5_flip_timing flip_timing;
 uint64_t flip_timing_report_ns;
#endif
 pthread_t thread;
 atomic_bool stopping;
 unsigned next, pending_index, commit_seq;
 uint64_t flips, composites;
 struct flight_frame flight[FLIGHT_FRAMES];
 uint64_t flight_head, flight_baseline_hash;
 atomic_uint_fast64_t flight_point;     /* the wlroots thread writes it at a commit; the display thread reads it */
 uint32_t flight_baseline_commit, flight_baseline_index;
 unsigned flight_follow;
 bool flight_baseline, flight_reported;
 uint32_t flight_samples[3][64];
 uint64_t flight_last_impulse_flip;


 uint64_t profile_prev_flip_ns, profile_prev_scene_ns, profile_window_ns;
 /* The commit in flight and the frame before it, for late_stats (display thread only). */
 struct ps5wl_late_stats late_stats;
 uint64_t late_commit_ns, late_render_ns, late_present_ns, late_prev_present_ns, late_prev_gap_ns;
 uint32_t late_commit_seq;
 struct ps5wl_profile_stats profile_flips, profile_scenes, profile_input;
#if PS5WL_PROFILE
 struct gpud_profile profile_main;
 struct gpud_profile_stamp profile_last_main;
#endif
 struct timespec first_flip;
 pixman_region32_t stale[BUFFER_COUNT];
 uint32_t yoff[128], xoff[];
};
/* The first input edge since the last committed frame waits for its
 * presentation. Idle re-flips do not claim to display a new input result. */
static atomic_uint_fast64_t input_first_ms_plus1;
void ps5_profile_input_event(uint32_t event_ms) {
 uint64_t expected = 0;
 atomic_compare_exchange_strong_explicit(&input_first_ms_plus1, &expected,
  (uint64_t)event_ms + 1, memory_order_relaxed, memory_order_relaxed);
}
static void profile_report(struct ps5_backend *b, uint64_t when_ns) {
 if (!b->profile_window_ns) b->profile_window_ns = when_ns;
 if (when_ns - b->profile_window_ns < 15000000000ull) return;
 const struct ps5wl_profile_summary f = ps5wl_profile_summarize(&b->profile_flips);
 const struct ps5wl_profile_summary s = ps5wl_profile_summarize(&b->profile_scenes);
 const struct ps5wl_profile_summary in = ps5wl_profile_summarize(&b->profile_input);
 ps5log("profile frame interval_ns=%llu flips=%llu mean_us=%llu p50_us=%llu p99_us=%llu max_us=%llu over20ms=%llu",
  (unsigned long long)(when_ns - b->profile_window_ns), (unsigned long long)f.count,
  (unsigned long long)f.mean_us, (unsigned long long)f.p50_us,
  (unsigned long long)f.p99_us, (unsigned long long)f.max_us, (unsigned long long)f.over_20ms);
 ps5log("profile scene commits=%llu mean_us=%llu p50_us=%llu p99_us=%llu max_us=%llu over20ms=%llu",
  (unsigned long long)s.count, (unsigned long long)s.mean_us,
  (unsigned long long)s.p50_us, (unsigned long long)s.p99_us,
  (unsigned long long)s.max_us, (unsigned long long)s.over_20ms);
 ps5log("profile input-to-next-commit count=%llu mean_us=%llu p50_us=%llu p99_us=%llu max_us=%llu",
  (unsigned long long)in.count, (unsigned long long)in.mean_us,
  (unsigned long long)in.p50_us, (unsigned long long)in.p99_us, (unsigned long long)in.max_us);
 ps5log("profile late-frames animating=%llu guest=%llu gpu-wait=%llu other=%llu pauses=%llu",
  (unsigned long long)b->late_stats.animating, (unsigned long long)b->late_stats.guest, (unsigned long long)b->late_stats.gpu,
  (unsigned long long)b->late_stats.other, (unsigned long long)b->late_stats.pauses);
 memset(&b->late_stats, 0, sizeof(b->late_stats));
 memset(&b->profile_flips, 0, sizeof(b->profile_flips));
 memset(&b->profile_scenes, 0, sizeof(b->profile_scenes));
 memset(&b->profile_input, 0, sizeof(b->profile_input));
 b->profile_window_ns = when_ns;
 {
  char fl[512];
  if (ps5_backend_flip_line(fl, sizeof(fl)) > 0) ps5log("%s", fl);
 }
}
static struct ps5_backend *from_output(struct wlr_output *output) {
 struct ps5_backend *b = wl_container_of(output, b, output); return b;
}
static struct ps5_render_buffer *from_buffer(struct wlr_buffer *base) {
 struct ps5_render_buffer *buffer = wl_container_of(base, buffer, base);
 return buffer;
}
static void render_buffer_destroy(struct wlr_buffer *base) {
 PS5_SAFETY_MARK_CALLBACK("videoout_buffer_destroy");
 struct ps5_render_buffer *buffer = from_buffer(base);
 wlr_buffer_finish(base);
 buffer->created = false;
}
static bool render_buffer_host(struct wlr_buffer *base,
 struct wlr_host_memory_attributes *attributes) {
 PS5_SAFETY_MARK_CALLBACK("videoout_buffer_host");
 struct ps5_render_buffer *buffer = from_buffer(base);
 *attributes = (struct wlr_host_memory_attributes){
  .data = buffer->backend->buffers[buffer->index].data,
  .size = buffer->backend->mode.buffer_bytes, .format = DRM_FORMAT_XBGR8888, .scanout = true,
 };
 return true;
}
static const struct wlr_buffer_impl render_buffer_impl = {
 .destroy = render_buffer_destroy, .get_host_memory = render_buffer_host,
};
static struct wlr_buffer *allocator_create_buffer(struct wlr_allocator *base,
 int width, int height, const struct wlr_drm_format *format) {
 PS5_SAFETY_MARK_CALLBACK("videoout_allocator_create_buffer");
 struct ps5_allocator *allocator = wl_container_of(base, allocator, base);
 if (width != allocator->backend->mode.width || height != allocator->backend->mode.height ||
     format->format != DRM_FORMAT_XBGR8888)
  return NULL;
 bool implicit = false;
 for (size_t i = 0; i < format->len; ++i)
  implicit |= format->modifiers[i] == DRM_FORMAT_MOD_INVALID;
 if (!implicit) return NULL;
 for (unsigned i = 0; i < BUFFER_COUNT; ++i) {
  struct ps5_render_buffer *buffer = &allocator->backend->render_buffers[i];
  if (buffer->created) continue;
  buffer->backend = allocator->backend; buffer->index = i; buffer->created = true;
  wlr_buffer_init(&buffer->base, &render_buffer_impl, width, height);
  return &buffer->base;
 }
 ps5log("VideoOut allocator exhausted three registered scanouts");
 return NULL;
}
static void allocator_destroy(struct wlr_allocator *base) {
 PS5_SAFETY_MARK_CALLBACK("videoout_allocator_destroy");
 struct ps5_allocator *allocator = wl_container_of(base, allocator, base);
 free(allocator);
}
static const struct wlr_allocator_interface allocator_impl = {
 .create_buffer = allocator_create_buffer, .destroy = allocator_destroy,
};
struct wlr_allocator *ps5_allocator_create(struct wlr_backend *base) {
 struct ps5_backend *b = wl_container_of(base, b, base);
 struct ps5_allocator *allocator = calloc(1, sizeof(*allocator));
 if (!allocator) return NULL;
 allocator->backend = b;
 b->gpu = true;
 wlr_allocator_init(&allocator->base, &allocator_impl, WLR_BUFFER_CAP_HOST_MEMORY);
 return &allocator->base;
}
/* ---- direct scanout: the wlroots thread's side ---------------------------------------------------------------------------------------- */
static void d_guest_add(void *arg);
static void d_guest_remove(void *arg);
static void guest_forget(struct ps5_backend *b, int i) {
 b->direct.guest[i].forgetting = ps5_display_run(b->disp, d_guest_remove, &b->guest_ref[i]);
}
/* Forget the images their owner dropped; release those the display thread has let go of. */
static void guest_reap(struct ps5_backend *b) {
 for (int i = 0; i < (int)PS5_VO_GUESTS; i++) {
  const enum ps5_guest_state state = ps5_direct_state(&b->direct, i);
  if (state == PS5_GUEST_FREE) continue;
  struct wlr_buffer *buffer = b->direct.guest[i].key;
  if (state == PS5_GUEST_RELEASED) {
   ps5_direct_free(&b->direct, i);
   wlr_buffer_unlock(buffer);
  } else if (!b->direct.guest[i].forgetting && buffer->dropped) {
   guest_forget(b, i);
  }
 }
}
/* The display thread registers an image within a fraction of a millisecond.  Its first frame waits for that rather than being composited; where every set is in use the
 * answer comes with the next flip. */
#define GUEST_REGISTER_WAIT_NS 20000000ull
static bool guest_unanswered(struct ps5_backend *b, int i) { return ps5_direct_state(&b->direct, i) == PS5_GUEST_WANTED; }
static void guest_wait(struct ps5_backend *b, int i) {
 struct timespec until;
 clock_gettime(CLOCK_MONOTONIC, &until);
 const uint64_t ns = (uint64_t)until.tv_nsec + GUEST_REGISTER_WAIT_NS;
 until.tv_sec += (time_t)(ns / 1000000000ull);
 until.tv_nsec = (long)(ns % 1000000000ull);
 pthread_mutex_lock(&b->guest_mutex);
 while (guest_unanswered(b, i) && !pthread_cond_timedwait(&b->guest_answered, &b->guest_mutex, &until)) {}
 pthread_mutex_unlock(&b->guest_mutex);
}
/* Whether the display can show this guest image itself in this commit; has it registered with VideoOut on first sight. */
static enum ps5_scanout_path guest_scanout(struct ps5_backend *b, const struct wlr_output_state *s,
 const struct ps5_scanout_image *image) {
 const enum ps5_scanout_path path = ps5_scanout_qualify(image, b->mode.width, b->mode.height);
 if (path != PS5_PATH_DIRECT) return path;
 /* The whole image over the whole screen, or it is composited. */
 const struct wlr_box *dst = &s->buffer_dst_box;
 const struct wlr_fbox *src = &s->buffer_src_box;
 if ((!wlr_box_empty(dst) && (dst->x || dst->y || dst->width != b->mode.width || dst->height != b->mode.height)) ||
     (!wlr_fbox_empty(src) && (src->x != 0 || src->y != 0 || src->width != image->width || src->height != image->height)))
  return PS5_PATH_OVERLAY;
 if (b->render_unproven) return PS5_PATH_UNPROVEN;
 int i = ps5_direct_find(&b->direct, s->buffer);
 if (i < 0) {
  i = ps5_direct_claim(&b->direct, s->buffer, image);
  const int oldest = ps5_direct_oldest(&b->direct, b->current_buffer, b->pending_buffer, s->buffer);
  if (oldest >= 0) guest_forget(b, oldest);
  if (i < 0) return PS5_PATH_NO_SLOT;
  wlr_buffer_lock(s->buffer);
  if (!ps5_display_run(b->disp, d_guest_add, &b->guest_ref[i])) {
   ps5_direct_free(&b->direct, i);
   wlr_buffer_unlock(s->buffer);
   return PS5_PATH_REGISTERING;
  }
  guest_wait(b, i);
 } else if (ps5_direct_want(&b->direct, i)) {
  if (ps5_display_run(b->disp, d_guest_add, &b->guest_ref[i])) guest_wait(b, i);
  else ps5_direct_defer(&b->direct, i);
 }
 switch (ps5_direct_state(&b->direct, i)) {
 case PS5_GUEST_REGISTERED: return PS5_PATH_DIRECT;
 case PS5_GUEST_FAILED: return PS5_PATH_REGISTER_FAILED;
 default: return PS5_PATH_REGISTERING;
 }
}
/* committing: the commit of a state that was just tested. A guest image accepted then is not asked again: the display thread may have regrouped it since, and a commit
 * that fails here would be taken for a lost GPU (d_submit shows our last buffer if it ever finds no registration). */
static bool output_check(struct ps5_backend *b, const struct wlr_output_state *s, bool committing) {
 uint32_t allowed = WLR_OUTPUT_STATE_BACKEND_OPTIONAL | WLR_OUTPUT_STATE_BUFFER |
 WLR_OUTPUT_STATE_ENABLED | WLR_OUTPUT_STATE_MODE | WLR_OUTPUT_STATE_RENDER_FORMAT;
 if (s->committed & ~allowed) return false;
 if ((s->committed & WLR_OUTPUT_STATE_MODE) &&
 (s->mode_type != WLR_OUTPUT_STATE_MODE_CUSTOM || s->custom_mode.width != b->mode.width ||
 s->custom_mode.height != b->mode.height || s->custom_mode.refresh != b->mode.refresh_mhz)) return false;
 if (s->committed & WLR_OUTPUT_STATE_LAYERS) {
  for (size_t i = 0; i < s->layers_len; ++i) s->layers[i].accepted = false;
 }
 if (!(s->committed & WLR_OUTPUT_STATE_BUFFER)) return true;
 /* With the Vulkan renderer only our render targets and qualifying zero-copy guest images reach VideoOut: never a wl_shm client buffer through the CPU
  * tile-copy fallback. */
 if (b->gpu && s->buffer->impl != &render_buffer_impl) {
  struct ps5_scanout_image image;
  if (!ps5_zc_buffer_scanout(s->buffer, &image)) return false;
  if (committing) return ps5_direct_find(&b->direct, s->buffer) >= 0;
  const enum ps5_scanout_path path = guest_scanout(b, s, &image);
  ps5_zc_buffer_scanout_result(s->buffer, b->output.commit_seq + 1, path);
  return path == PS5_PATH_DIRECT;
 }
 return s->buffer->width == b->mode.width && s->buffer->height == b->mode.height;
}
static bool output_test(struct wlr_output *output, const struct wlr_output_state *s) {
 PS5_SAFETY_MARK_CALLBACK("videoout_output_test");
 return output_check(from_output(output), s, false);
}
static uint64_t mono_ns(void) {
 struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
 return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

#if PS5WL_PF
struct pcomp_frame_event pcomp_frame_event;

static int pcomp_submit_flip(struct ps5_backend *b, unsigned index, uint64_t flip_id, uint32_t commit_seq) {
 PCOMP_START(t);
 int rc = sceVideoOutSubmitFlip(b->video, index, 1, flip_id);
 PCOMP_END(COMP_FLIP_SUBMIT, t, commit_seq, flip_id, ((uint64_t)index << 32) | (uint32_t)rc);
 if (rc == 0) b->pf_flip_commit_seq = commit_seq;
 return rc;
}
static void pcomp_send_frame(struct wlr_output *output, unsigned reason) {
 const uint64_t t = pcomp_pf_start();
 if (t) pcomp_frame_event = (struct pcomp_frame_event){t, reason};
 wlr_output_send_frame(output);
 if (t) pcomp_frame_event.t = 0;
}
#define VIDEOOUT_SUBMIT_RAW(b, index, flip_id, commit_seq) pcomp_submit_flip((b), (index), (flip_id), (commit_seq))
#define VIDEOOUT_FRAME(output, reason) pcomp_send_frame((output), (reason))
#else
#define VIDEOOUT_SUBMIT_RAW(b, index, flip_id, commit_seq) sceVideoOutSubmitFlip((b)->video, (index), 1, (flip_id))
#define VIDEOOUT_FRAME(output, reason) wlr_output_send_frame(output)
#endif
/* FL1 ledger (fe: flip line, see ps5_backend_flip_line): relaxed counters, cumulative. Written by the dispatch thread (submit, completion) and the
 * videoout-flip thread (equeue timeouts); read by the 15 s report and by any thread that asks for the line. */
static atomic_uint_fast64_t fl_submits, fl_submit_fail, fl_submit_us_max, fl_completed, fl_lat_us_sum, fl_lat_us_max, fl_eq_timeouts, fl_pending_since_ns;
static void video_failed(struct ps5_backend *b, const char *why, int rc);
static int fl_submit(struct ps5_backend *b, unsigned index, uint64_t flip_id, uint32_t commit_seq) {
 const uint64_t t0 = mono_ns();
 const int rc = VIDEOOUT_SUBMIT_RAW(b, index, flip_id, commit_seq);
 const uint64_t t1 = mono_ns();
 const uint64_t us = t1 > t0 ? (t1 - t0) / 1000 : 0;
 atomic_fetch_add_explicit(&fl_submits, 1, memory_order_relaxed);
 if (us > atomic_load_explicit(&fl_submit_us_max, memory_order_relaxed)) atomic_store_explicit(&fl_submit_us_max, us, memory_order_relaxed);
 if (rc) {
  atomic_fetch_add_explicit(&fl_submit_fail, 1, memory_order_relaxed);
  video_failed(b, "SubmitFlip", rc);
 } else atomic_store_explicit(&fl_pending_since_ns, t1, memory_order_relaxed);
 return rc;
}
static struct ps5_flip_pacing __attribute__((unused)) d_pacing(const struct ps5_backend *b) {
 struct ps5_flip_pacing p = { .period_ns = ps5_display_period_ns(b->disp), .last_flip_ns = ps5_display_last_flip_ns(b->disp) };
 return p;
}
/* What VideoOut scans out for this flip index, for the pointer. */
static struct ps5_pointer_picture d_picture(const struct ps5_backend *b, unsigned index) {
 if (index < BUFFER_COUNT)
  return (struct ps5_pointer_picture){ .id = index, .pixels = b->buffers[index].data,
   .width = (uint32_t)b->mode.width, .height = (uint32_t)b->mode.height };
 const struct ps5_scanout_image *image = &b->direct.guest[index - BUFFER_COUNT].image;
 return (struct ps5_pointer_picture){ .id = index, .pixels = image->data, .width = image->width, .height = image->height,
  .bgra = image->format == PS5_VO_BGRA8 };
}
/* ps5_display_ops.submit: display thread. */
static int d_submit(void *ctx, unsigned index, uint64_t flip_id, uint32_t commit_seq, bool idle) {
 struct ps5_backend *b = ctx;
 if (atomic_load_explicit(&b->stopping, memory_order_acquire)) return -1;   /* teardown closed the handle: no recovery */
 unsigned slot = index;
 if (index < BUFFER_COUNT) {
  b->render_index = index;
 } else {
  const int guest = ps5_direct_slot(&b->direct, (int)index - BUFFER_COUNT);
  if (guest < 0) { ps5log("direct scanout image lost its registration: showing buffer %u instead", b->render_index); index = b->render_index; }
  slot = guest < 0 ? b->render_index : (unsigned)guest;
 }
 const struct ps5_pointer_picture picture = d_picture(b, index);
 if (ps5_pointer_show(&b->pointer, &picture, !idle)) b->flight_baseline = false;
 return fl_submit(b, slot, flip_id, commit_seq);
}
/* fe: flip n/fail/us_max = SubmitFlip calls, failures, slowest call; pend/age_ms = a submitted flip whose VideoOut event has not arrived, and its age;
 * eq_to = 100 ms equeue waits that timed out while a flip was pending; lat_us_avg/max = submit to event; zc = the zero-copy image ledger. */
int ps5_backend_flip_line(char *buf, size_t n) {
 const uint64_t since = atomic_load_explicit(&fl_pending_since_ns, memory_order_relaxed);
 const uint64_t now = mono_ns();
 const uint64_t done = atomic_load_explicit(&fl_completed, memory_order_relaxed);
 char zc[384];
 if (ps5_zc_scanout_line(zc, sizeof(zc)) < 0) zc[0] = '\0';
 return snprintf(buf, n, "fe: flip n/fail/us_max=%llu/%llu/%llu pend/age_ms=%u/%llu eq_to=%llu lat_us_avg/max=%llu/%llu %s",
  (unsigned long long)atomic_load_explicit(&fl_submits, memory_order_relaxed),
  (unsigned long long)atomic_load_explicit(&fl_submit_fail, memory_order_relaxed),
  (unsigned long long)atomic_load_explicit(&fl_submit_us_max, memory_order_relaxed),
  since ? 1u : 0u, (unsigned long long)(since && now > since ? (now - since) / 1000000ull : 0),
  (unsigned long long)atomic_load_explicit(&fl_eq_timeouts, memory_order_relaxed),
  (unsigned long long)(done ? atomic_load_explicit(&fl_lat_us_sum, memory_order_relaxed) / done : 0),
  (unsigned long long)atomic_load_explicit(&fl_lat_us_max, memory_order_relaxed), zc);
}
/* Every successful SubmitFlip: where in the vblank interval it was submitted (flip_timing build only). */
static void flip_submitted(struct ps5_backend *b, int idle) {
#if PS5WL_FLIP_TIMING
 { const struct ps5_flip_pacing p = d_pacing(b); ps5_flip_timing_submit(&b->flip_timing, &p, mono_ns(), idle); }
#else
 (void)b; (void)idle;
#endif
}

static void flight_line(const struct flight_frame *f) {
 static const char *const names[] = {"commit", "render", "flip", "idle"};
 ps5log("gpu-flight t=%llu kind=%s commit=%u flip=%llu index=%u point=%llu hash=%016llx ok=%u",
  (unsigned long long)f->when_ns, names[f->kind], f->commit,
  (unsigned long long)f->flip, f->index, (unsigned long long)f->point,
  (unsigned long long)f->hash, f->ok);
}

static void flight_record(struct ps5_backend *b, enum flight_kind kind, uint64_t when_ns,
                          uint32_t index, uint64_t hash, bool ok, uint32_t commit) {
 struct flight_frame *f = &b->flight[b->flight_head++ % FLIGHT_FRAMES];
 *f = (struct flight_frame){when_ns, atomic_load_explicit(&b->flight_point, memory_order_relaxed), hash, b->flips,
                            commit, index, kind, ok};
 if (b->flight_follow) {
  flight_line(f);
  --b->flight_follow;
 }
}

static void flight_dump(struct ps5_backend *b, const char *reason) {
 const uint64_t first = b->flight_head > FLIGHT_FRAMES ? b->flight_head - FLIGHT_FRAMES : 0;
 ps5log("gpu-flight anomaly=%s records=%llu follow=32", reason,
  (unsigned long long)(b->flight_head - first));
 for (uint64_t i = first; i < b->flight_head; i++)
  flight_line(&b->flight[i % FLIGHT_FRAMES]);
 b->flight_follow = 32;
}

/* An idle flip sends the same immutable output buffer again. A different CPU
 * view of 64 sites without an intervening output commit is an anomaly;
 * changing guest content is outside this detector's contract. The GPU may
 * write without a C store, so each sample needs a volatile physical load. */
static uint64_t flight_hash(struct ps5_backend *b, uint32_t *samples) {
 const volatile uint32_t *pixels = b->buffers[ps5_display_displayed(b->disp)].data;
 uint64_t hash = UINT64_C(1469598103934665603);
 for (unsigned y = 0; y < 8; y++)
  for (unsigned x = 0; x < 8; x++) {
   const unsigned px = (2 * x + 1) * b->mode.width / 16;
   const unsigned py = (2 * y + 1) * b->mode.height / 16;
   const uint32_t pixel = pixels[(py / 128) * (128 * b->mode.width) + (b->xoff[px] ^ b->yoff[py % 128])];
   if (samples) samples[y * 8 + x] = pixel;
   hash ^= pixel;
   hash *= UINT64_C(1099511628211);
  }
 return hash;
}

/* One-frame speckle is a large impulse against two near-identical neighbours,
 * unlike scene motion. This is a diagnostic trigger, not a proof of cause. */
static unsigned flight_rgb_distance(uint32_t a, uint32_t b) {
 unsigned distance = 0;
 for (unsigned channel = 0; channel < 3; channel++) {
  const unsigned shift = channel * 8, x = (a >> shift) & 255, y = (b >> shift) & 255;
  const unsigned delta = x > y ? x - y : y - x;
  if (delta > distance) distance = delta;
 }
 return distance;
}

static void flight_check_impulse(struct ps5_backend *b) {
 if (b->flips < 3 || (b->flight_last_impulse_flip &&
     b->flips - b->flight_last_impulse_flip < 128)) return;
 const uint32_t *a = b->flight_samples[(b->flips - 2) % 3];
 const uint32_t *middle = b->flight_samples[(b->flips - 1) % 3];
 const uint32_t *c = b->flight_samples[b->flips % 3];
 unsigned stable = 0, impulse = 0;
 for (unsigned i = 0; i < 64; i++) {
  if (flight_rgb_distance(a[i], c[i]) >= 16) continue;
  stable++;
  if (flight_rgb_distance(a[i], middle[i]) > 60 &&
      flight_rgb_distance(middle[i], c[i]) > 60) impulse++;
 }
 if (stable >= 16 && impulse >= 8) {
  b->flight_last_impulse_flip = b->flips;
  ps5log("gpu-flight impulse changed=%u stable=%u middle_flip=%llu", impulse,
   stable, (unsigned long long)(b->flips - 1));
  flight_dump(b, "transient-scanout-impulse");
 }
}

static bool output_commit(struct wlr_output *output, const struct wlr_output_state *s) {
 PS5_SAFETY_MARK_CALLBACK("videoout_output_commit");
 struct ps5_backend *b = from_output(output);
 if (!output_check(b, s, true)) return false;
 /* The display thread's idle clock reads this; published before any flip can depend on it. */
 ps5_display_set_enabled(b->disp, (s->committed & WLR_OUTPUT_STATE_ENABLED) ? s->enabled : output->enabled);
 if (!(s->committed & WLR_OUTPUT_STATE_BUFFER)) return true;
 if (b->pending) {
  ps5log("output commit rejected: hardware flip pending index=%u", b->pending_index);
  return false;
 }
 const uint32_t seq = output->commit_seq + 1;
 /* A guest image on screen stays readable by the display until this commit's flip completes: done waits for that flip. */
 const bool guest_on_screen = b->gpu && b->current_buffer && b->current_buffer->impl != &render_buffer_impl;
 if (b->gpu && s->buffer->impl != &render_buffer_impl) {
  const unsigned index = BUFFER_COUNT + (unsigned)ps5_direct_find(&b->direct, s->buffer);
  struct wlr_buffer *locked = wlr_buffer_lock(s->buffer);
  if (!ps5_display_commit(b->disp, index, seq, false)) {
   wlr_buffer_unlock(locked); ps5log("display thread queue refused the commit"); return false;
  }
  ps5_done_commit(&b->done_gate, seq, true, guest_on_screen);
  atomic_store_explicit(&b->flight_point, 0, memory_order_relaxed);
  b->done_outstanding = b->render_wait != NULL; b->done_seq = seq;
  b->pending_buffer = locked;
  b->pending_index = index; b->pending = true;
  b->pending_since_ns = mono_ns(); b->pending_stall_reported = false;
  b->commit_seq = seq;
  PDISP_BACKEND_COMMIT(b->commit_seq);
  PCOMP_EVENT(COMP_OUTPUT_COMMIT, b->commit_seq, 0, index);
  guest_reap(b);
  return true;
 }
 if (s->buffer->impl == &render_buffer_impl) {
  struct ps5_render_buffer *buffer = from_buffer(s->buffer);
  if (buffer->backend != b || s->buffer == b->current_buffer) return false;
  /* wlroots' host-memory render pass is submitted, not waited for (wlroots patch 0005): a worker waits for its timeline
   * point off this thread and releases the flip on the display thread itself (render_wait.c on_done), then this thread's
   * render_ready() reports the render done (the guest image is free, frame callbacks go out). Holding the buffer through the
   * flip keeps the on-screen image immutable. This thread never calls SubmitFlip. */
  const uint64_t point = b->renderer && b->render_wait && wlr_renderer_is_vk(b->renderer) ?
   wlr_vk_renderer_host_submit_point(b->renderer) : 0;
  atomic_store_explicit(&b->flight_point, point, memory_order_relaxed);

  struct wlr_buffer *locked = wlr_buffer_lock(s->buffer);
  if (point) {
   if (!ps5_render_wait_submit(b->render_wait, seq, point)) {
    wlr_buffer_unlock(locked); ps5log("GPU render wait queue refused the commit"); return false;
   }
   b->flip_deferred = true;
  } else {
   PCOMP_EVENT(COMP_RENDER_DONE, seq, 0, 1);
  }
  if (!ps5_display_commit(b->disp, buffer->index, seq, point != 0)) {
   wlr_buffer_unlock(locked); ps5log("display thread queue refused the commit"); return false;
  }
  ps5_done_commit(&b->done_gate, seq, false, guest_on_screen);
  if (!point && b->render_wait) ps5_render_wait_post(b->render_wait, seq);
  b->done_outstanding = b->render_wait != NULL; b->done_seq = seq;
  b->pending_buffer = locked;
  b->pending_index = buffer->index; b->pending = true;
  b->pending_since_ns = mono_ns(); b->pending_stall_reported = false;
  b->commit_seq = seq;
  PDISP_BACKEND_COMMIT(b->commit_seq);
  PCOMP_EVENT(COMP_OUTPUT_COMMIT, b->commit_seq, point, buffer->index);

  if (++b->composites == 1 || b->composites % (60 * 15) == 0)
   ps5log("vulkan composed buffer count=%llu index=%u no_cpu_tile_copy=1",
    (unsigned long long)b->composites, buffer->index);
  guest_reap(b);
  return true;
 }
 void *pixels; uint32_t format; size_t stride;
 if (!wlr_buffer_begin_data_ptr_access(s->buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ,
 &pixels, &format, &stride)) return false;
 if (format != DRM_FORMAT_XRGB8888 && format != DRM_FORMAT_ARGB8888 &&
  format != DRM_FORMAT_XBGR8888 && format != DRM_FORMAT_ABGR8888) {
  ps5log("unsupported scanout source format=%08x", format);
  wlr_buffer_end_data_ptr_access(s->buffer); return false;
 }
 pixman_region32_t damage;
 pixman_region32_init(&damage);
 if (s->committed & WLR_OUTPUT_STATE_DAMAGE) pixman_region32_copy(&damage, &s->damage);
 else pixman_region32_union_rect(&damage, &damage, 0, 0, b->mode.width, b->mode.height);
 pixman_region32_intersect_rect(&damage, &damage, 0, 0, b->mode.width, b->mode.height);
 /* Each scanout has its own history: preserve damage from the intervening flip. */
 for (unsigned i = 0; i < BUFFER_COUNT; ++i)
  pixman_region32_union(&b->stale[i], &b->stale[i], &damage);
 int n; pixman_box32_t *rects = pixman_region32_rectangles(&b->stale[b->next], &n);
 uint32_t *dst = b->buffers[b->next].data;
 for (int r = 0; r < n; ++r) {
  for (int y = rects[r].y1; y < rects[r].y2; ++y) {
   const uint32_t *src = (const uint32_t *)((const char *)pixels + y * stride);
   uint32_t band = (y / 128) * (128 * b->mode.width), yo = b->yoff[y % 128];
   for (int x = rects[r].x1; x < rects[r].x2; ++x)
    dst[band + (b->xoff[x] ^ yo)] =
     (format == DRM_FORMAT_XRGB8888 || format == DRM_FORMAT_ARGB8888) ?
      ps5_videoout_swap_red_blue(src[x]) : src[x];
  }
 }
 /* WC scanout stores must be globally visible before the flip ioctl. */
 __asm__ volatile("sfence" ::: "memory");
 wlr_buffer_end_data_ptr_access(s->buffer);
 pixman_region32_fini(&damage);
 PCOMP_EVENT(COMP_RENDER_DONE, seq, 0, 1);
 if (!ps5_display_commit(b->disp, b->next, seq, false)) { ps5log("display thread queue refused the commit"); return false; }
 pixman_region32_clear(&b->stale[b->next]);
 b->pending_index = b->next;
 b->next = (b->next + 1) % BUFFER_COUNT;
 b->pending = true;
 b->pending_since_ns = mono_ns(); b->pending_stall_reported = false;
 b->commit_seq = seq;
 atomic_store_explicit(&b->flight_point, 0, memory_order_relaxed);

 PDISP_BACKEND_COMMIT(b->commit_seq);
 PCOMP_EVENT(COMP_OUTPUT_COMMIT, b->commit_seq, 0, b->pending_index);
 b->done_outstanding = b->render_wait != NULL; b->done_seq = b->commit_seq;
 ps5_done_commit(&b->done_gate, b->commit_seq, false, false);
 if (b->render_wait) ps5_render_wait_post(b->render_wait, b->commit_seq); /* the CPU copy above is the render */
 if (++b->composites == 1 || b->composites % (60 * 15) == 0)
  ps5log("pixman composed buffer count=%llu damaged_rects=%d stride=%zu format=%08x",
   (unsigned long long)b->composites, n, stride, format);
 return true;
}
static void output_destroy(struct wlr_output *output) {
 PS5_SAFETY_MARK_CALLBACK("videoout_output_destroy");
 wlr_backend_destroy(&from_output(output)->base);
}
/* ---- the pointer: wlroots' thread says where it is and what it looks like, the display thread draws it ----------------------------------- */
static void input_shown(struct ps5_backend *b, uint64_t when_ns) {
 const uint64_t input_ms_plus1 = atomic_exchange_explicit(&input_first_ms_plus1, 0, memory_order_relaxed);
 if (!input_ms_plus1) return;
 const uint32_t input_age_ms = (uint32_t)(when_ns / 1000000) - (uint32_t)(input_ms_plus1 - 1);
 if (input_age_ms < 60000) ps5wl_profile_add(&b->profile_input, (uint64_t)input_age_ms * 1000000);
}
static void d_pointer(void *arg) {
 struct ps5_backend *b = arg;
 atomic_store(&b->pointer_posted, false);
 if (!ps5_pointer_redraw(&b->pointer)) return;
 b->flight_baseline = false;        /* the picture on screen is not the one the flight recorder saw */
 input_shown(b, mono_ns());
}
static void pointer_changed(struct ps5_backend *b) {
 if (!b->disp) return;             /* wlroots takes its cursor away while the output is destroyed */
 if (!atomic_exchange(&b->pointer_posted, true) && !ps5_display_run(b->disp, d_pointer, b)) atomic_store(&b->pointer_posted, false);
}
static bool output_move_cursor(struct wlr_output *output, int x, int y) {
 struct ps5_backend *b = from_output(output);
 ps5_pointer_move(&b->pointer, x, y);
 pointer_changed(b);
 return true;
}
static bool output_set_cursor_pixels(struct wlr_output *output, const struct wlr_output_cursor_pixels *cursor) {
 struct ps5_backend *b = from_output(output);
 struct ps5_pointer_image image;
 if (cursor) image = (struct ps5_pointer_image){ .src = cursor->argb, .src_width = cursor->width, .src_height = cursor->height,
  .sx = cursor->src_box.x, .sy = cursor->src_box.y, .sw = cursor->src_box.width, .sh = cursor->src_box.height,
  .width = cursor->dst_width, .height = cursor->dst_height, .hot_x = cursor->hotspot_x, .hot_y = cursor->hotspot_y };
 if (!ps5_pointer_set(&b->pointer, cursor ? &image : NULL)) return false;
 pointer_changed(b);
 return true;
}
/* A composite is about to sample this buffer, which may be the guest image that is on screen. */
static void output_composite_reads(struct wlr_output *output, struct wlr_buffer *buffer) {
	struct ps5_scanout_image image;
	if (ps5_zc_buffer_scanout(buffer, &image)) ps5_pointer_lift(&from_output(output)->pointer, image.data);
}
static const struct wlr_output_impl output_impl = {
 .test = output_test, .commit = output_commit, .destroy = output_destroy,
 .set_cursor_pixels = output_set_cursor_pixels, .move_cursor = output_move_cursor, .composite_reads = output_composite_reads,
};
static void *flip_thread(void *data) {
 struct ps5_backend *b = data;
 if (ps5_safety_thread_stack(1)) { ps5log("flip thread sigaltstack failed errno=%d", errno); return NULL; }
 ps5_ui_thread_priority("videoout-flip");
 struct ps5_hb *hb = ps5_hb_register("flip", 1000);      /* sceKernelWaitEqueue is waited in 100 ms slices: a longer silence is an SDK call that does not return */
#if PS5WL_PF
 const uint32_t pf_tid = pcomp_pf_tid();
#endif
#if PS5WL_PROFILE
 struct gpud_profile profile;
 static const char *const reasons[] = { "videoout-wait", "flip-pipe", "other" };
 gpud_profile_init_reasons(&profile, "ps5wl-videoout", reasons);
#endif
 ps5log("flip waiter thread started kevent_bytes=%zu", sizeof(struct kevent));
 while (!atomic_load(&b->stopping)) {
  ps5_hb_beat(hb);
#if PS5WL_PF
  ps5pf_thread_cpu_tick("flip");
#endif
  struct kevent event; int count = 0; unsigned timeout = 100000;
#if PS5WL_PROFILE
  const struct gpud_profile_stamp wait_start = gpud_profile_now();
#endif
  int rc = sceKernelWaitEqueue(b->queue, &event, 1, &count, &timeout);
#if PS5WL_PROFILE
  const struct gpud_profile_stamp wait_end = gpud_profile_now();
  gpud_profile_add(&profile, GPUD_POLL, wait_start, wait_end);
  gpud_profile_report(&profile, wait_end.wall_ns, 0);
#endif
  if (atomic_load(&b->stopping)) break;
  if ((rc || count == 0) && atomic_load_explicit(&fl_pending_since_ns, memory_order_relaxed))
   atomic_fetch_add_explicit(&fl_eq_timeouts, 1, memory_order_relaxed);
  if (rc || count == 0) continue;
  /* The event goes straight to the display thread (the flip bookkeeping, idle clock and the next queued flip live there). */
#if PS5WL_PF
  atomic_store_explicit(&b->pf_flip_tid, pf_tid, memory_order_relaxed);
#endif
  if (!ps5_display_flip_event(b->disp, mono_ns())) ps5log("display thread queue refused a flip event");
#if PS5WL_PROFILE
  gpud_profile_add(&profile, GPUD_RECV, gpud_profile_now(), gpud_profile_now());
#endif
 }
 ps5_hb_idle(hb);
#if PS5WL_PROFILE
 gpud_profile_report(&profile, gpud_profile_clock(CLOCK_MONOTONIC), 1);
#endif
 return NULL;
}
/* ---- VideoOut recovery and system-event revalidation (video_recover.h, sysevent.h) ----
 * Everything below runs on the display thread (display_thread.h) except the sysevent poller, which only publishes a generation. */
#define VIDEO_STALL_PROBE_NS 1500000000ull   /* a submitted flip this old with no event: probe the handle */
#define VIDEO_STALL_REOPEN_NS 3000000000ull  /* ... and this old: re-open even if the probe passes */
#define VIDEO_STALL_REOPEN_MAX 3             /* forced re-opens without a completed flip in between */
#define SYSTEM_TICK_MS 250
#define SYSEVENT_POLL_MS 100
static void recover_log(void *ctx, const char *line) { (void)ctx; ps5log("%s", line); }
static int recover_foreground(void *ctx) {
 (void)ctx;
 struct ps5_app_info app = {0};
 const int big = sceSystemServiceGetAppIdOfRunningBigApp();
 if (sceKernelGetAppInfo(getpid(), &app) || big <= 0) return -1;   /* unknown, e.g. while the system UI restarts */
 return app.app_id == (uint32_t)big;
}
static int recover_probe(void *ctx, int video) {
 (void)ctx;
 uint64_t status[16] = {0};
 return sceVideoOutGetFlipStatus(video, status);
}
/* ---- the display's refresh rate (video_mode.h, ps5_video_rate_ask) ---- */
static int rate_supported(void *ctx, uint64_t mode) { return sceVideoOutIsOutputSupported(*(const int *)ctx, mode, NULL, NULL, 0); }
static int rate_configure(void *ctx, uint64_t mode) { return sceVideoOutConfigureOutput(*(const int *)ctx, mode, NULL, NULL, 0); }
static uint64_t rate_vblank_ns(void *ctx) {
 const int video = *(const int *)ctx;
 uint64_t start = 0;
 for (unsigned i = 0; i <= 6; i++) {          /* the first wait finds the refresh */
  if (sceVideoOutWaitVblank(video)) return 0;
  if (!i) start = mono_ns();
 }
 return (mono_ns() - start) / 6;
}
static uint32_t rate_resolution(void *ctx) {
 struct ps5_video_output_status status = {0};
 return sceVideoOutGetOutputStatus(*(const int *)ctx, &status) ? 0 : status.resolution;
}
static const struct ps5_video_rate_ops rate_ops = {
 .supported = rate_supported, .configure = rate_configure, .vblank_ns = rate_vblank_ns, .resolution = rate_resolution,
};
static int video_edid(uint8_t edid[PS5WL_RAW_EDID_BYTES]) {
 memset(edid, 0, PS5WL_RAW_EDID_BYTES);
 return sceVideoOutGetHdmiRawEdid_(edid, PS5WL_RAW_EDID_BYTES);
}
/* The mode this handle shows, at 119.88 Hz if the display has it. *supported and *token: the two answers video_rate_check compares. */
static struct ps5_video_mode video_mode(int video, bool sink_2160p, int *supported, uint64_t *token) {
 struct ps5_video_resolution_status status = {0};
 int rc = sceVideoOutGetResolutionStatus(video, &status);
 const struct ps5_video_rate rate = ps5_video_rate_ask(&rate_ops, &video, ps5_video_mode_from_status(rc, &status).refresh_mhz, sink_2160p);
 rc = sceVideoOutGetResolutionStatus(video, &status);
 struct ps5_video_mode mode = ps5_video_mode_from_status(rc, &status);
 mode.refresh_mhz = rate.refresh_mhz;
 *supported = rate.supported;
 *token = status.refresh_rate;
 ps5log("VideoOut resolution rc=%#x full=%ux%u pane=%ux%u refresh_token=%llu; scanout=%dx%d refresh_mHz=%d (119.88 Hz: supported=%#x configure=%#x)",
  rc, status.full_width, status.full_height, status.pane_width, status.pane_height,
  (unsigned long long)status.refresh_rate, mode.width, mode.height, mode.refresh_mhz, rate.supported, rate.configured);
 return mode;
}
/* Display thread: the rate is asked for on this handle, and wlroots' thread told if it is another one. */
static struct ps5_video_mode d_video_mode(struct ps5_backend *b, int video) {
 uint8_t edid[PS5WL_RAW_EDID_BYTES];
 const bool sink_2160p = !video_edid(edid) && ps5wl_edid_has_2160p(edid, sizeof(edid));
 const struct ps5_video_mode mode = video_mode(video, sink_2160p, &b->rate_supported, &b->rate_token);
 if (atomic_exchange(&b->refresh_mhz, mode.refresh_mhz) != mode.refresh_mhz) {
  ps5_display_set_period(b->disp, ps5_video_period_ns(mode.refresh_mhz));
  ps5_display_wake(b->disp);
 }
 return mode;
}
/* After a system event the display may be another one, or have another output: ask again only if VideoOut's answers changed. */
static void video_rate_check(struct ps5_backend *b) {
 int video = b->video;
 struct ps5_video_resolution_status status = {0};
 if (sceVideoOutGetResolutionStatus(video, &status)) return;
 if (status.refresh_rate == b->rate_token && rate_supported(&video, PS5_OUTPUT_MODE_119_88) == b->rate_supported) return;
 (void)d_video_mode(b, video);
}
static int recover_open(void *ctx) {
 (void)ctx;
 const int video = sceVideoOutOpen(0xff, 0, 0, NULL);
 ps5log("VideoOut recovery: SYSTEM open=%#x", video);
 if (video >= 0) ps5_safety_video(video);   /* the watchdog and fatal paths close the current handle */
 return video;
}
static int recover_close(void *ctx, int video) { (void)ctx; (void)video; return ps5_safety_close(); }
static int recover_add_flip_event(void *ctx, int video) {
 struct ps5_backend *b = ctx;
 const int rc = sceVideoOutAddFlipEvent(b->queue, video, NULL);
 ps5log("VideoOut recovery: AddFlipEvent rc=%#x", rc);
 return rc;
}
static int recover_set_flip_rate(void *ctx, int video) {
 (void)ctx;
 const int rc = sceVideoOutSetFlipRate(video, 0);
 ps5log("VideoOut recovery: SetFlipRate rc=%#x", rc);
 return rc;
}
static int recover_register_buffers(void *ctx, int video) {
 struct ps5_backend *b = ctx;
 /* The registered buffers are sized for the original mode; a re-negotiated display cannot take them. */
 const struct ps5_video_mode mode = d_video_mode(b, video);
 if (mode.width != b->mode.width || mode.height != b->mode.height) {
  ps5log("VideoOut recovery: display mode is now %dx%d, registered buffers are %dx%d",
   mode.width, mode.height, b->mode.width, b->mode.height);
  return -1;
 }
 struct ps5_video_attr attr = {0};
 sceVideoOutSetBufferAttribute2(&attr, ps5_vo_pixel_format(PS5_VO_RGBA8), 0, b->mode.width, b->mode.height, 0, 0, 0);
 const int rc = sceVideoOutRegisterBuffers2(video, 0, 0, b->buffers, BUFFER_COUNT, &attr, 0, NULL);
 ps5log("VideoOut recovery: RegisterBuffers2 rc=%#x %dx%d", rc, b->mode.width, b->mode.height);
 if (rc == 0) {
  b->video = video;               /* the guest sets go to the new handle */
  ps5_direct_reregister(&b->direct);
 }
 return rc;
}
/* ---- direct scanout: the display thread's side (every VideoOut registration call) -------------------------------------------------------- */
static int d_register_set(void *ctx, unsigned set, unsigned first_slot, void *const *data, unsigned n, const struct ps5_scanout_image *like) {
 struct ps5_backend *b = ctx;
 struct ps5_video_buffer buffers[PS5_VO_GUESTS] = {0};
 for (unsigned i = 0; i < n; i++) buffers[i].data = data[i];
 struct ps5_video_attr attr = {0};
 sceVideoOutSetBufferAttribute2(&attr, ps5_vo_pixel_format(like->format), 0, like->width, like->height, 0, 0, 0);
 const int rc = sceVideoOutRegisterBuffers2(b->video, (int)set, (int)first_slot, buffers, (int)n, &attr, 0, NULL);
 ps5log("VideoOut guest RegisterBuffers2 rc=%#x set=%u slot=%u n=%u %ux%u format=%#llx address=%p", rc, set, first_slot, n,
  like->width, like->height, (unsigned long long)ps5_vo_pixel_format(like->format), data[0]);
 return rc;
}
static int d_unregister_set(void *ctx, unsigned set) {
 struct ps5_backend *b = ctx;
 const int rc = sceVideoOutUnregisterBuffers(b->video, (int)set);
 ps5log("VideoOut guest UnregisterBuffers rc=%#x set=%u", rc, set);
 return rc;
}
static uint32_t guest_bit(int index) {
 return index >= BUFFER_COUNT ? 1u << (index - BUFFER_COUNT) : 0;
}
/* The guest entries on screen, flipping or queued. */
static uint32_t d_in_use(struct ps5_backend *b) {
 return guest_bit((int)ps5_display_displayed(b->disp)) | guest_bit(ps5_display_queued_index(b->disp)) |
  (ps5_display_hw_pending(b->disp) ? guest_bit((int)ps5_display_hw_index(b->disp)) : 0);
}
static void d_collect(struct ps5_backend *b) {
 if (ps5_direct_collect(&b->direct, d_in_use(b))) ps5_display_wake(b->disp);
}
static void d_guest_answer(struct ps5_backend *b) {
 pthread_mutex_lock(&b->guest_mutex);
 pthread_cond_broadcast(&b->guest_answered);
 pthread_mutex_unlock(&b->guest_mutex);
}
static void d_guest_add(void *arg) {
 const struct ps5_guest_ref *ref = arg;
 struct ps5_backend *b = ref->backend;
 if (ps5_display_video_down(b->disp)) ps5_direct_defer(&b->direct, ref->i);
 else ps5_direct_add(&b->direct, ref->i, d_in_use(b));
 d_guest_answer(b);
}
static void d_guest_remove(void *arg) {
 const struct ps5_guest_ref *ref = arg;
 ps5_direct_remove(&ref->backend->direct, ref->i);
 d_collect(ref->backend);
}
static const struct ps5_video_ops video_ops = {
 .foreground = recover_foreground, .probe = recover_probe, .open = recover_open, .close = recover_close,
 .add_flip_event = recover_add_flip_event, .set_flip_rate = recover_set_flip_rate,
 .register_buffers = recover_register_buffers, .log = recover_log,
};
static int sysevent_get_status(void *ctx, void *status) { (void)ctx; return sceSystemServiceGetStatus(status); }
static int sysevent_receive(void *ctx, void *event) { (void)ctx; return sceSystemServiceReceiveEvent(event); }
/* The console crashes an app that does not answer the suspend notification within 15 s. A freeze that takes longer goes on in the core. */
#define PRE_SUSPEND_STORAGE_MS 12000
static void (*storage_hook)(void *data, bool freeze, unsigned timeout_ms);
static void *storage_data;
void ps5_backend_set_storage_hook(void (*storage)(void *, bool, unsigned), void *data) {
 storage_data = data; storage_hook = storage;
}
static void guest_storage(bool freeze, unsigned timeout_ms) { if (storage_hook) storage_hook(storage_data, freeze, timeout_ms); }
/* In the background a close leaves about a second: start writing now. Also after a suspension, where it thaws the guest's disks. */
static void sysevent_background(void *ctx) { (void)ctx; guest_storage(false, 0); }
static void sysevent_pre_suspend(void *ctx) {
 (void)ctx;
 guest_storage(true, PRE_SUSPEND_STORAGE_MS);
 (void)sceSystemServiceDeclareReadyForSuspend();
}
/* Nobody answers the notification any more, nor one that came since the last poll. */
static void sysevent_stopped(void *ctx) {
 (void)ctx;
 (void)sceSystemServiceDisableSuspendNotification();
 (void)sceSystemServiceDeclareReadyForSuspend();
}
static const struct ps5_sysevent_api sysevent_sdk = {
 .get_status = sysevent_get_status, .receive = sysevent_receive, .log = recover_log,
 .background = sysevent_background, .pre_suspend = sysevent_pre_suspend, .resumed = sysevent_background,
 .stopped = sysevent_stopped,
};
static void sysevent_thread_init(void) {
 if (ps5_safety_thread_stack(6)) ps5log("sysevent thread sigaltstack failed errno=%d", errno);
 (void)sceSystemServiceEnableSuspendNotification();   /* refused: a close kills the app without PS5_SYSEVENT_PRE_SUSPEND, the core's exit handler still puts the data on the disks */
}

/* The handle can no longer be trusted (a SubmitFlip failed, or revalidation found it dead): stop submitting and let
 * the recovery timer re-establish it. Idempotent. A failure on a freshly recovered handle counts against it. */
static void video_failed(struct ps5_backend *b, const char *why, int rc) {
 ps5_video_recovery_note_failure(&b->recovery);
 if (!ps5_display_video_down(b->disp)) {
  ps5_display_set_video_down(b->disp, true);
  ps5log("VideoOut down: %s rc=%#x handle=%d flips=%llu pending=%d queued=%d; recovering",
   why, (unsigned)rc, b->video, (unsigned long long)b->flips, ps5_display_hw_pending(b->disp), ps5_display_commit_queued(b->disp));
 }
 ps5_display_timer_set(b->disp, PS5_DT_RECOVER, 1);
}
static void video_fatal(struct ps5_backend *b) {
 static const char failed[] = "STOP VideoOut recovery failed; preserving GPU mappings\n";
 ps5log("VideoOut recovery failed after %u attempts, handle=%d; exiting", b->recovery.failures, b->video);
 ps5log_emergency_write(failed, sizeof(failed) - 1);
 ps5log_flush_wait(250);
 ps5_process_exit(2);
}
/* The new handle is registered: whatever flip was in flight on the old one is lost, so submit the pending one again
 * (a commit still waiting for its render submits on its own when the render lands); with nothing pending, restart
 * the idle flips and the frame clock. */
static void video_recovered(struct ps5_backend *b) {
 atomic_store_explicit(&fl_pending_since_ns, 0, memory_order_relaxed);
 ps5log("VideoOut recovered: handle=%d pending=%d queued=%d index=%u", b->video, ps5_display_hw_pending(b->disp),
  ps5_display_commit_queued(b->disp), ps5_display_hw_index(b->disp));
 if (b->input) ps5_input_revalidate(b->input, "videoout-recovered", true);
 ps5_display_recovered(b->disp);
}
static void video_recover_tick(struct ps5_backend *b) {
 if (!ps5_display_video_down(b->disp)) return;
 int video = b->video;
 const enum ps5_video_step step = ps5_video_recover_step(&b->recovery, &video_ops, b, mono_ns() / 1000000ull, &video);
 b->video = video;
 if (step == PS5_VIDEO_FATAL) video_fatal(b);
 if (step == PS5_VIDEO_RETRY) ps5_display_timer_set(b->disp, PS5_DT_RECOVER, ps5_video_retry_delay_ms(&b->recovery));
 else video_recovered(b);
}
/* A system event or a stalled flip asks whether the display is still ours. Healthy: nothing happens. */
static void video_revalidate(struct ps5_backend *b, const char *why, bool force) {
 const enum ps5_video_check check = ps5_video_check(&video_ops, b, b->video);
 ps5log("VideoOut revalidate (%s): %s handle=%d%s", why,
  check == PS5_VIDEO_ALIVE ? "alive" : check == PS5_VIDEO_NOT_FOREGROUND ? "not-foreground" : "dead", b->video,
  force ? " forced" : "");
 if (check == PS5_VIDEO_ALIVE && !force) { video_rate_check(b); return; }
 video_failed(b, why, 0);
}
static void system_tick(struct ps5_backend *b) {
 const char *why = NULL;
 bool force = false;
#if PS5WL_POWER
 /* The console's power timer is ticked here, not on the input thread (an SDK IPC that may block) nor the wlroots thread: the input paths only set a flag. */
 if (b->input && ps5_input_take_activity(b->input)) ps5_power_activity();
#endif
 const uint64_t generation = b->sysmon ? ps5_sysevent_monitor_generation(b->sysmon) : 0;
 if (generation != b->sysevent_seen) {
  b->sysevent_seen = generation;
  why = "system-event";
  if (b->input) ps5_input_revalidate(b->input, "system-event", false);
 }
 /* A flip that was submitted but never completes: either the handle died silently or the display is gone. */
 const uint64_t since = atomic_load_explicit(&fl_pending_since_ns, memory_order_relaxed), now = mono_ns();
 if (!ps5_display_video_down(b->disp) && ps5_display_hw_pending(b->disp) && since && now > since &&
     now - since >= VIDEO_STALL_PROBE_NS && now >= b->next_stall_probe_ns) {
  b->next_stall_probe_ns = now + 1000000000ull;
  if (!why) why = "flip-stall";
  if (now - since >= VIDEO_STALL_REOPEN_NS && b->stall_reopens < VIDEO_STALL_REOPEN_MAX) {
   force = true; ++b->stall_reopens;
  }
 }
 if (why && !ps5_display_video_down(b->disp)) video_revalidate(b, why, force);
 ps5_display_timer_set(b->disp, PS5_DT_SYSTEM, SYSTEM_TICK_MS);
}
#if PS5WL_POWER
static void refresh_power(struct ps5_backend *b) {
 ps5_power_refresh("periodic");
 ps5_display_timer_set(b->disp, PS5_DT_POWER, 10000);
}
#endif

/* ---- the display thread's hooks (display_thread.h): they run on that thread --------------------------------------------------------------- */
static void d_committed(void *ctx, unsigned index, uint32_t commit_seq, bool deferred) {
 struct ps5_backend *b = ctx;
 (void)deferred;
 const uint64_t committed = mono_ns();
 flight_record(b, FLIGHT_COMMIT, committed, index, 0, true, commit_seq);
 b->late_commit_seq = commit_seq;
 b->late_commit_ns = committed;
 b->late_render_ns = 0;
 b->late_present_ns = ps5_display_last_guest_present_ns(b->disp);
 if (index >= BUFFER_COUNT) ps5_direct_touch(&b->direct, (int)index - BUFFER_COUNT);
}
static void d_submitted(void *ctx, unsigned index, uint32_t commit_seq, bool idle) {
 struct ps5_backend *b = ctx;
 (void)commit_seq;
 flip_submitted(b, idle);
 if (!idle) return;
 const unsigned displayed = ps5_display_displayed(b->disp);
 if (displayed >= BUFFER_COUNT) return;     /* a guest image: the flight recorder watches our own buffers */
 const uint64_t hash = flight_hash(b, NULL);
 flight_record(b, FLIGHT_IDLE, mono_ns(), index, hash, true, 0);
 if (b->flight_baseline && !b->flight_reported &&
     b->flight_baseline_commit == 0 &&
     b->flight_baseline_index == displayed && hash != b->flight_baseline_hash) {
  b->flight_reported = true;
  flight_dump(b, "idle-scanout-changed");
 }
}
static void d_render_handled(void *ctx, uint32_t commit_seq, bool ok) {
 struct ps5_backend *b = ctx;
 const uint64_t handled = mono_ns();
 flight_record(b, FLIGHT_RENDER, handled, ps5_display_hw_index(b->disp), 0, ok, commit_seq);
 if (commit_seq == b->late_commit_seq) b->late_render_ns = handled;
 PCOMP_AT(COMP_RENDER_HANDLED, handled, commit_seq, atomic_load_explicit(&b->flight_point, memory_order_relaxed), ok);
 if (!ok) flight_dump(b, "render-wait-failed");
}
static void d_render_on_done(void *ctx, uint32_t commit_seq, bool ok) {
 struct ps5_backend *b = ctx;
 if (!ps5_display_render_done(b->disp, commit_seq, ok)) ps5log("display thread queue refused a render completion");
}
static void d_flip_completing(void *ctx, uint64_t when_ns, bool idle) {
 struct ps5_backend *b = ctx;
 (void)idle;
#if PS5WL_PF
 const uint32_t pf_commit_seq = b->pf_flip_commit_seq;
 const uint32_t pf_tid = atomic_load_explicit(&b->pf_flip_tid, memory_order_relaxed);
 PCOMP_EVENT(COMP_FLIP_HANDLE, pf_commit_seq, b->flips + 1, ps5_display_hw_index(b->disp));
 const uint64_t pf_received = when_ns;
 if (ps5pf_sample_contains(pf_received)) {
  const uint64_t period = ps5_display_period_ns(b->disp);
  const uint64_t prev = ps5_display_last_flip_ns(b->disp);
  uint64_t missed = UINT64_MAX;
  if (period && prev && pf_received > prev) {
   const uint64_t intervals = (pf_received - prev + (period - 1) / 2) / period;
   missed = intervals > 1 ? intervals - 1 : 0;
  }
  ps5pf_rec(COMP_FLIP_RECV, pf_tid, pf_received, pf_received, pf_commit_seq, b->flips + 1, ps5_display_hw_index(b->disp));
  ps5pf_rec(COMP_VBLANK, pf_tid, pf_received, pf_received, pf_commit_seq, b->flips + 1, missed);
 }
#endif
#if PS5WL_PROFILE
 const struct gpud_profile_stamp profile_now = gpud_profile_now();
 if (b->profile_last_main.wall_ns)
  gpud_profile_add(&b->profile_main, GPUD_POLL, b->profile_last_main, profile_now);
 b->profile_last_main = profile_now;
 gpud_profile_report(&b->profile_main, profile_now.wall_ns, 0);
#endif
 ps5_video_recovery_confirmed(&b->recovery);
 b->stall_reopens = 0;
 {
  const uint64_t since = atomic_exchange_explicit(&fl_pending_since_ns, 0, memory_order_relaxed);
  atomic_fetch_add_explicit(&fl_completed, 1, memory_order_relaxed);
  if (since && when_ns > since) {
   const uint64_t us = (when_ns - since) / 1000;
   atomic_fetch_add_explicit(&fl_lat_us_sum, us, memory_order_relaxed);
   if (us > atomic_load_explicit(&fl_lat_us_max, memory_order_relaxed)) atomic_store_explicit(&fl_lat_us_max, us, memory_order_relaxed);
  }
 }
#if PS5WL_FLIP_TIMING
 {
  const struct ps5_flip_pacing pacing = d_pacing(b);
  if (pacing.last_flip_ns && when_ns > pacing.last_flip_ns)
   ps5_flip_timing_complete(&b->flip_timing, &pacing, when_ns - pacing.last_flip_ns);
  if (!b->flip_timing_report_ns) b->flip_timing_report_ns = when_ns;
  if (when_ns - b->flip_timing_report_ns >= 15000000000ull) {
   char line[1024]; int n = snprintf(line, sizeof(line), "flip-timing period_us=%llu submit offset ms honored/missed (frame|idle):",
    (unsigned long long)(pacing.period_ns / 1000));
   for (unsigned k = 0; k < 2 && n > 0 && n < (int)sizeof(line) - 160; k++) {
    n += snprintf(line + n, sizeof(line) - (size_t)n, " %s", k ? "idle" : "frame");
    for (unsigned i = 0; i < PS5_FLIP_TIMING_BUCKETS && n < (int)sizeof(line) - 40; i++)
     n += snprintf(line + n, sizeof(line) - (size_t)n, " %u:%u/%u", i * 2, b->flip_timing.honored[k][i], b->flip_timing.missed[k][i]);
   }
   ps5log("%s", line);
   memset(b->flip_timing.honored, 0, sizeof(b->flip_timing.honored));
   memset(b->flip_timing.missed, 0, sizeof(b->flip_timing.missed));
   b->flip_timing_report_ns = when_ns;
  }
 }
#endif
}
static void d_flip_done(void *ctx, uint64_t when_ns, bool idle, uint32_t seq, unsigned index, uint64_t flips) {
 struct ps5_backend *b = ctx;
 (void)idle;
 b->flips = flips;
 const unsigned displayed = index;
 ps5_pointer_shown(&b->pointer, index);              /* before W hands the previous picture back to its owner */
 if (displayed >= BUFFER_COUNT) {
  /* A guest image is on screen: its pixels are the guest's to change, and the recorder's three-frame history starts again after it. */
  memset(b->flight_samples, 0, sizeof(b->flight_samples));
  b->flight_baseline = false;
  flight_record(b, FLIGHT_FLIP, when_ns, displayed, 0, true, seq);
 } else {
  const uint64_t hash = flight_hash(b, b->flight_samples[b->flips % 3]);
  flight_record(b, FLIGHT_FLIP, when_ns, displayed, hash, true, seq);
  flight_check_impulse(b);
  if (!b->flight_baseline || b->flight_baseline_commit != seq ||
      b->flight_baseline_index != displayed) {
   b->flight_baseline_hash = hash;
   b->flight_baseline_commit = seq;
   b->flight_baseline_index = displayed;
   b->flight_baseline = true;
   b->flight_reported = false;
  } else if (!b->flight_reported && hash != b->flight_baseline_hash) {
   b->flight_reported = true;
   flight_dump(b, "idle-flip-completed-changed");
  }
 }
 d_collect(b);                                       /* what this flip took off the screen may be released */
 if (ps5_direct_add_waiting(&b->direct, d_in_use(b))) d_guest_answer(b);
 if (b->flips == 1) { b->first_flip.tv_sec = (time_t)(when_ns / 1000000000ull); b->first_flip.tv_nsec = (long)(when_ns % 1000000000ull); }
 const uint64_t flip_gap_ns = b->profile_prev_flip_ns && when_ns >= b->profile_prev_flip_ns ?
  when_ns - b->profile_prev_flip_ns : 0;
 if (flip_gap_ns)
  ps5wl_profile_add(&b->profile_flips, flip_gap_ns);
 b->profile_prev_flip_ns = when_ns;
 if (seq) {
  if (b->profile_prev_scene_ns && when_ns >= b->profile_prev_scene_ns) {
   const uint64_t scene_gap_ns = when_ns - b->profile_prev_scene_ns;
   ps5wl_profile_add(&b->profile_scenes, scene_gap_ns);
   ps5wl_late_add(&b->late_stats, ps5_display_period_ns(b->disp), b->late_prev_gap_ns, scene_gap_ns,
    b->late_present_ns - b->late_prev_present_ns, b->late_render_ns ? b->late_render_ns - b->late_commit_ns : 0);
   b->late_prev_gap_ns = scene_gap_ns;
#if PS5WL_PROFILE && defined(PS5WL_SESSION) && PS5WL_SESSION
   /* Idle re-flips keep the display alive; a >100 ms hardware gap on
    * an actual new commit is a real compositor/output stall. */
   if (flip_gap_ns > 100000000)
    ps5wl_session_trace_request();
#endif
  }
  b->profile_prev_scene_ns = when_ns;
  b->late_prev_present_ns = b->late_present_ns;
  input_shown(b, when_ns);
 }
 profile_report(b, when_ns);
 const uint64_t second = (1000000000ull + ps5_display_period_ns(b->disp) / 2) / ps5_display_period_ns(b->disp);   /* in refreshes */
 /* One cheap process-local peak sample per ~second only after the PS5's
  * measured ~1.5 GiB pressure threshold. This does not query gpud or VMMAP
  * on the hot flip path; the full breakdown remains on the 15 s cadence. */
 if (b->flips % second == 0 && b->flips % (second * 15) != 0) {
  struct rusage usage = {0};
  if (getrusage(RUSAGE_SELF, &usage) == 0 && usage.ru_maxrss >= 1536L * 1024L)
   ps5log("VideoOut pressure count=%llu rss_peak_kb=%lld",
    (unsigned long long)b->flips, (long long)usage.ru_maxrss);
 }
 if (b->flips == 1 || b->flips % (second * 15) == 0) {
  const double elapsed = (double)(when_ns - ((uint64_t)b->first_flip.tv_sec * 1000000000ull + (uint64_t)b->first_flip.tv_nsec)) / 1e9;
  struct rusage usage = {0};
  int rss_rc = getrusage(RUSAGE_SELF, &usage);
  struct ps5wl_gpud_memory_usage gpu_memory = {0};
  int gpu_mem_rc = ps5wl_gpud_memory_try_snapshot(&gpu_memory);
  ps5log("VideoOut flip complete count=%llu elapsed=%.3f rate=%.2fHz"
   " rss_rc=%d rss_peak_kb=%lld gpu_mem_rc=%d anon_live=%llu"
   " blob_shm_live=%llu backing_live=%llu"
   " virgl_ctx_created=%llu virgl_ctx_destroyed=%llu virgl_ctx_live=%llu",
   (unsigned long long)b->flips, elapsed, elapsed > 0 ? (b->flips - 1) / elapsed : 0,
   rss_rc, rss_rc ? -1LL : (long long)usage.ru_maxrss, gpu_mem_rc,
   (unsigned long long)gpu_memory.anon_live,
   (unsigned long long)gpu_memory.blob_shm_live,
   (unsigned long long)gpu_memory.backing_live,
   (unsigned long long)gpu_memory.virgl_contexts_created,
   (unsigned long long)gpu_memory.virgl_contexts_destroyed,
   (unsigned long long)gpu_memory.virgl_contexts_live);
  uint64_t status[16] = {0};
  int rc = sceVideoOutGetFlipStatus(b->video, status);
  ps5log("VideoOut GetFlipStatus rc=%#x displayed_marker=%llu expected=%llu",
   rc, (unsigned long long)status[3], (unsigned long long)b->flips);
 }
}
static void d_timer(void *ctx, enum ps5_display_timer which, uint64_t now) {
 struct ps5_backend *b = ctx;
 (void)now;
 if (atomic_load_explicit(&b->stopping, memory_order_acquire)) return;
 switch (which) {
 case PS5_DT_RECOVER: video_recover_tick(b); break;
 case PS5_DT_SYSTEM: system_tick(b); break;
 case PS5_DT_POWER:
#if PS5WL_POWER
  refresh_power(b);
#endif
  break;
 default: break;
 }
}
static void d_thread_init(void *ctx) {
 (void)ctx;
 if (ps5_safety_thread_stack(8)) ps5log("display thread sigaltstack failed errno=%d", errno);
 ps5_ui_thread_priority("videoout-display");
 ps5log("display thread started");
}
static bool capture_ready_d(void *arg) { return ps5_capture_serve(arg); }

/* ---- the wlroots thread's side of the flips ---------------------------------------------------------------------------------------------- */
static void report_done(struct ps5_backend *b, uint32_t commit_seq) {
 if (commit_seq == b->done_seq) b->done_outstanding = false;
 if (b->render_done) b->render_done(b->render_done_data, commit_seq);
}
static void render_take(struct ps5_backend *b);
/* The display runs at another rate: make it the output's mode, which tells the guest. True: the commit is on its way (wlroots clears the
 * picture for a new mode) and its flip asks for the next frame. */
static bool rate_apply(struct ps5_backend *b) {
 const int refresh_mhz = atomic_load(&b->refresh_mhz);
 if (refresh_mhz == b->output.refresh || b->pending || !b->output.enabled) return false;
 b->mode.refresh_mhz = refresh_mhz;
 b->period_ns = ps5_video_period_ns(refresh_mhz);
 struct wlr_output_state state;
 wlr_output_state_init(&state);
 wlr_output_state_set_custom_mode(&state, b->mode.width, b->mode.height, refresh_mhz);
 wlr_output_send_request_state(&b->output, &state);
 wlr_output_state_finish(&state);
 return b->pending;
}
/* A commit's flip completed on VideoOut (the display thread decided and submitted it): report the presentation, then ask for the next frame. */
static void w_flip_done(struct ps5_backend *b, const struct ps5_display_event *ev) {
 if (!b->pending) return;
 render_take(b);      /* this commit's render result was written before its flip was released */
 b->pending = false;
 struct timespec when = { .tv_sec = (time_t)(ev->when_ns / 1000000000ull), .tv_nsec = (long)(ev->when_ns % 1000000000ull) };
 PDISP_FLIP_COMPLETE(&when, b->commit_seq);
 if (b->vblank_notify)
  b->vblank_notify(b->vblank_notify_data, ev->when_ns);
 if (b->pending_buffer) {
  wlr_buffer_unlock(b->current_buffer);
  b->current_buffer = b->pending_buffer;
  b->pending_buffer = NULL;
 }
 struct timespec guest_when = when;
 ps5_guest_clock_from_host_timespec(&guest_when);
 struct wlr_output_event_present event = { .commit_seq = b->commit_seq,
 .presented = true, .when = guest_when, .seq = ev->flips, .refresh = b->period_ns,
 .flags = WLR_OUTPUT_PRESENT_VSYNC | WLR_OUTPUT_PRESENT_HW_COMPLETION };
 if (b->commit_seq) wlr_output_send_present(&b->output, &event);
 /* A frame scanned out directly, and one that replaced a guest image on screen, is done now: the previous buffer is off the screen. */
 if (ps5_done_flip(&b->done_gate, b->commit_seq)) report_done(b, b->commit_seq);
 b->commit_seq = 0;
 if (rate_apply(b)) return;
 PDISP_FRAME_EVENT(PDISP_EV_FLIP_READY);
 VIDEOOUT_FRAME(&b->output, 0);
 PDISP_FRAME_EVENT_END();
}
static int display_events_ready(int fd, uint32_t mask, void *data) {
 struct ps5_safety_marker marker = ps5_safety_marker_enter("videoout_display_events");
 (void)fd; (void)mask;
 struct ps5_backend *b = data;
 struct ps5_display_event events[4];
 uint64_t idle_completions = 0, idle_when_ns = 0;
 bool frame_needed = false, commit_completed = false;
 unsigned n;
 do {
  uint64_t idle = 0;
  n = ps5_display_take(b->disp, events, 4, &idle, &idle_when_ns, &frame_needed);
  idle_completions += idle;
  for (unsigned i = 0; i < n; i++) {
   w_flip_done(b, &events[i]);
   commit_completed = true;
  }
 } while (n == 4);
 if (!commit_completed) (void)rate_apply(b);
 /* An idle re-flip completed (the display thread keeps flipping while this thread is busy: they are coalesced): the scene may draw again,
  * unless a commit of ours is already queued behind it (that one's own completion asks). */
 if (idle_completions && !commit_completed && !b->pending && b->output.enabled) {
  PDISP_FRAME_EVENT(PDISP_EV_FLIP_READY);
  VIDEOOUT_FRAME(&b->output, 0);
  PDISP_FRAME_EVENT_END();
 }
 if (frame_needed && b->output.enabled && !b->pending) wlr_output_schedule_frame(&b->output);
 guest_reap(b);
 ps5_safety_marker_leave(marker);
 return 0;
}
/* The render of a commit completed (or its bounded wait failed). The display thread already flipped it (the worker released the
 * flip itself); this reports the render done: the guest image is free and frame callbacks go out.  When a guest image was on screen at
 * the commit, that waits for the commit's own flip as well (done_gate). */
static void render_take(struct ps5_backend *b) {
 struct ps5_render_done done;
 while (b->render_wait && ps5_render_wait_take(b->render_wait, &done)) {
  if (!done.ok) ps5log("render wait failed or timed out commit_seq=%u: flipping; guest images stay retained until a later render completes", done.commit_seq);
  if (b->flip_deferred && done.commit_seq == b->commit_seq) b->flip_deferred = false;
  b->render_unproven = !done.ok;
  const bool report = ps5_done_render(&b->done_gate, done.commit_seq, done.ok != 0);
  if (!done.ok) {
   /* No completion proof: the render may still sample guest images, so neither their tickets nor the guest's
    * done and frame callbacks may go. One queue completes in order: the next successful wait proves this
    * render too and releases everything older. Schedule that render. */
   if (done.commit_seq == b->done_seq) b->done_outstanding = false;
   if (b->output.enabled) wlr_output_schedule_frame(&b->output);
  } else if (report) {
   report_done(b, done.commit_seq);
  }
#if PS5WL_PF
  /* Only a sampled pass owns this query point. Collect it even when render
   * completion just crossed the end of the window. */
  const uint64_t flight_point = atomic_load_explicit(&b->flight_point, memory_order_relaxed);
  if (done.ok && done.commit_seq == b->done_seq &&
      flight_point && pcomp_pf_gpu_clock) {
   uint64_t ticks[2];
   if (wlr_vk_renderer_pf_read(b->renderer, flight_point, ticks)) {
    const uint64_t t0 = pcomp_pf_gpu_clock(ticks[0]);
    const uint64_t t1 = pcomp_pf_gpu_clock(ticks[1]);
    if (t0 && t1 >= t0 && (ps5pf_sample_contains(t0) || ps5pf_sample_contains(t1)))
     ps5pf_rec(COMP_GPU_PASS, pcomp_pf_tid(), t0, t1, done.commit_seq, flight_point, 0);
   }
  }
#endif
 }
}
static int render_ready(int fd, uint32_t mask, void *data) {
 struct ps5_safety_marker marker = ps5_safety_marker_enter("videoout_render_ready");
 (void)fd; (void)mask;
 render_take(data);
 ps5_safety_marker_leave(marker);
 return 0;
}
static void first_frame(void *data) {
 struct ps5_safety_marker marker = ps5_safety_marker_enter("videoout_first_frame");
 struct ps5_backend *b = data;
 /* Initial output setup can already have submitted a GPU clear. Its flip
  * completion emits the first renderable frame; don't render while pending. */
 if (!b->pending) {
  PDISP_FRAME_EVENT(PDISP_EV_FIRST);
  VIDEOOUT_FRAME(&b->output, 2);
  PDISP_FRAME_EVENT_END();
 }
 ps5_safety_marker_leave(marker);
}
static bool backend_start(struct wlr_backend *base) {
 PS5_SAFETY_MARK_CALLBACK("videoout_backend_start");
 struct ps5_backend *b = wl_container_of(base, b, base);
 if (ps5_display_start(b->disp)) return false;
 if (pthread_create(&b->thread, NULL, flip_thread, b)) return false;
 b->thread_started = true;
 /* Receive and log every SystemService event (a SceShellUI restart included) and revalidate on it. */
 b->sysmon = ps5_sysevent_monitor_start(&sysevent_sdk, NULL, SYSEVENT_POLL_MS, sysevent_thread_init);
 if (!b->sysmon) ps5log("sysevent monitor thread failed: system events are not received");
 b->sysevent_seen = b->sysmon ? ps5_sysevent_monitor_generation(b->sysmon) : 0;
#if PS5WL_VIDEOOUT_ONLY
 b->output.enabled = true;
 for (int y = 0; y < b->mode.height; ++y) for (int x = 0; x < b->mode.width; ++x) {
  unsigned index = (y / 128) * (128 * b->mode.width) + (b->xoff[x] ^ b->yoff[y % 128]);
  ((uint32_t *)b->buffers[0].data)[index] = 0xff204060u;
  ((uint32_t *)b->buffers[1].data)[index] = 0xff604020u;
 }
 __asm__ volatile("sfence" ::: "memory");
 ps5_display_set_enabled(b->disp, true);
 b->pending = true; b->pending_index = 0; b->next = 1;
 if (!ps5_display_commit(b->disp, 0, 0, false)) return false;
 ps5log("VIDEOOUT_ONLY first flip queued");
#else
 wl_signal_emit_mutable(&base->events.new_output, &b->output);
 ps5log("output enumeration returned; starting input enumeration");
 ps5_input_start(b->input);
 wl_event_loop_add_idle(b->loop, first_frame, b);
#endif
 return true;
}
/* Attach the renderer whose host-memory passes this backend flips and the render-done report (NULL renderer: detach; stops
 * the waiter, so it must precede the renderer's destruction). */
void ps5_backend_set_render(struct wlr_backend *base, struct wlr_renderer *renderer,
 void (*render_done)(void *data, uint32_t commit_seq), void *data) {
 struct ps5_backend *b = wl_container_of(base, b, base);
 if (!renderer) {
  if (b->render_source) { wl_event_source_remove(b->render_source); b->render_source = NULL; }
  if (b->render_wait) { ps5_render_wait_destroy(b->render_wait); b->render_wait = NULL; }
 }
 b->renderer = renderer;
 b->render_done = render_done;
 b->render_done_data = data;
}
bool ps5_backend_render_done_pending(struct wlr_backend *base) {
 struct ps5_backend *b = wl_container_of(base, b, base);
 return b->done_outstanding;
}
void ps5_backend_guest_present(struct wlr_backend *base) {
 struct ps5_backend *b = wl_container_of(base, b, base);
 ps5_display_guest_present(b->disp, mono_ns());
}
/* A commit (or idle flip) that is still pending 100 ms after it was made is reported once.  "render" = the flip is submitted only after the commit's render completes, so the render-wait
 * worker (blocked in vkWaitSemaphores on the commit's timeline point, 2 s bound) owns the wait; "flip" = SubmitFlip returned and the videoout-flip thread waits for the VideoOut event
 * (sceKernelWaitEqueue, 100 ms slices) to be written to the flip pipe and handled by flip_ready on the dispatch thread. */
bool ps5_backend_stall_report(struct wlr_backend *base, uint64_t now_ns) {
 struct ps5_backend *b = wl_container_of(base, b, base);
 if (!b->pending || b->pending_stall_reported || !b->pending_since_ns || now_ns < b->pending_since_ns ||
     now_ns - b->pending_since_ns < 100000000ull) return false;
 b->pending_stall_reported = true;
 ps5log("frame-stall videoout commit_seq=%u flip_seq=%llu index=%u stage=%s age_ms=%llu flip_deferred=%d done_outstanding=%d done_seq=%u render_point=%llu waiting_on=%s",
  b->commit_seq, (unsigned long long)(ps5_display_flips(b->disp) + 1), b->pending_index, b->flip_deferred ? "render" : "flip",
  (unsigned long long)((now_ns - b->pending_since_ns) / 1000000ull), b->flip_deferred, b->done_outstanding, b->done_seq,
  (unsigned long long)atomic_load_explicit(&b->flight_point, memory_order_relaxed),
  b->flip_deferred ? "render-wait worker: vkWaitSemaphores(timeline point), then the display thread flips" :
                     "videoout-flip thread: sceKernelWaitEqueue for the flip event, then the display thread completes it and posts the presentation to the wlroots thread");
 {
  char fl[512];
  if (ps5_backend_flip_line(fl, sizeof(fl)) > 0) ps5log("%s", fl);
 }
 return true;
}
void ps5_backend_set_vblank(struct wlr_backend *base, void (*notify)(void *, uint64_t), void *data) {
 struct ps5_backend *b = wl_container_of(base, b, base);
 b->vblank_notify = notify;
 b->vblank_notify_data = data;
}
void ps5_backend_dispatch_input(struct wlr_backend *base) {
 struct ps5_backend *b = wl_container_of(base, b, base);
 if (b->input) ps5_input_dispatch_pending(b->input);
}
static bool render_wait_fn(void *ctx, uint64_t point, uint64_t timeout_ns) {
 struct ps5_backend *b = ctx;
 return wlr_vk_renderer_host_wait(b->renderer, point, timeout_ns);
}
static void render_thread_init(void) {
 if (ps5_safety_thread_stack(5)) ps5log("render wait thread sigaltstack failed errno=%d", errno);
 ps5_ui_thread_priority("render-wait");
}
static void backend_destroy(struct wlr_backend *base) {
 PS5_SAFETY_MARK_CALLBACK("videoout_backend_destroy");
 struct ps5_backend *b = wl_container_of(base, b, base);
 atomic_store(&b->stopping, true);
 ps5_sysevent_monitor_stop(b->sysmon); b->sysmon = NULL;
 /* SDL_ps5video.c@ee4c47d closes the handle to release registrations; no
  * explicit unregister of a currently scanned-out buffer is attempted.
  * Close before joining so cancellation cannot depend on the waiter. */
 if (b->video >= 0) {
  ps5log("VideoOut close-only teardown (SDL_ps5video.c@ee4c47d)");
  int rc = ps5_safety_close();
  ps5log("VideoOut close rc=%#x", rc);
  if (rc) ps5_process_exit(1); /* Never release still-owned scanout memory. */
 }
 if (b->thread_started) { ps5log("joining flip waiter"); pthread_join(b->thread, NULL); }
 if (b->render_source) wl_event_source_remove(b->render_source);
 ps5_render_wait_destroy(b->render_wait);
 if (b->disp_source) wl_event_source_remove(b->disp_source);
 ps5_display_destroy(b->disp);      /* joins the display thread (the handle is closed, the render worker joined) */
 b->disp = NULL;
 ps5_capture_destroy(b->capture);
 ps5_input_destroy(b->input);
 wlr_buffer_unlock(b->current_buffer);
 wlr_buffer_unlock(b->pending_buffer);
 /* The closed handle dropped every registration. */
 for (int i = 0; i < (int)PS5_VO_GUESTS; i++)
  if (ps5_direct_state(&b->direct, i) != PS5_GUEST_FREE) wlr_buffer_unlock(b->direct.guest[i].key);
 wlr_output_finish(&b->output);
 wlr_backend_finish(base);
 ps5_pointer_finish(&b->pointer);
 if (b->mapping) {
  int rc = sceKernelMunmap(b->mapping, b->memory_size);
  ps5log("direct munmap rc=%#x", rc); if (rc) ps5_process_exit(1);
 }
 if (b->allocated) {
  int rc = sceKernelReleaseDirectMemory(b->physical, b->memory_size);
  ps5log("direct release rc=%#x", rc); if (rc) ps5_process_exit(1);
 }
 if (b->queue) {
  int rc = sceKernelDeleteEqueue(b->queue);
  ps5log("DeleteEqueue rc=%#x", rc); if (rc) ps5_process_exit(1);
 }
 for (unsigned i = 0; i < BUFFER_COUNT; ++i) pixman_region32_fini(&b->stale[i]);
 ps5log("PS5 backend released VideoOut flips=%llu", (unsigned long long)b->flips);
 pthread_cond_destroy(&b->guest_answered);
 pthread_mutex_destroy(&b->guest_mutex);
 free(b);
}
static const struct wlr_backend_impl backend_impl = { .start = backend_start, .destroy = backend_destroy };
/* The debug capture: the display thread copies the displayed scanout once (a 64-bit read loop over the WC memory: far cheaper than a pixel at a time), and a
 * thread of its own encodes the copy, so the PNG's second of work never holds up a flip. */
static void scanout_snapshot(void *data, void *dst) {
 struct ps5_backend *b = data;
 const unsigned shown = ps5_display_displayed(b->disp);
 /* A guest image has our buffers' tiling and is no larger than the mode (ps5_scanout_qualify). */
 const struct ps5_scanout_image *guest = shown >= BUFFER_COUNT ? &b->direct.guest[shown - BUFFER_COUNT].image : NULL;
 b->snapshot_bgra = guest && guest->format == PS5_VO_BGRA8;
 b->snapshot_width = guest ? (int)guest->width : b->mode.width;
 b->snapshot_height = guest ? (int)guest->height : b->mode.height;
 const size_t bytes = guest ? ps5_vo_image_bytes(guest->width, guest->height) : b->mode.buffer_bytes;
 const volatile uint64_t *src = (const volatile uint64_t *)(guest ? guest->data : b->buffers[shown].data);
 uint64_t *out = dst;
 for (size_t i = 0; i < bytes / 8; i++) out[i] = src[i];
}
static uint32_t scanout_snapshot_pixel(const void *snapshot, void *data, unsigned x, unsigned y) {
 struct ps5_backend *b = data;
 const uint32_t *pixels = snapshot;
 x = x * (unsigned)b->snapshot_width / (unsigned)b->mode.width;
 y = y * (unsigned)b->snapshot_height / (unsigned)b->mode.height;
 const unsigned pitch = ((unsigned)b->snapshot_width + 127) / 128 * 128;
 const uint32_t pixel = pixels[(y / 128) * (128 * pitch) + (b->xoff[x] ^ b->yoff[y % 128])];
 return b->snapshot_bgra ? pixel : ps5_videoout_swap_red_blue(pixel);
}
struct wlr_backend *ps5_backend_create(struct wl_display *display) {
 /* Reference: SDL release-2.30.x-ps5 src/video/ps5/SDL_ps5video.c:188-242
  * (PS5_VideoInit): SYSTEM user, direct memory type3/prot0x33, equeue,
  * flip rate0 and RegisterBuffers2 attribute0x8000000022000000. */
 struct ps5_app_info app = {0};
 int foreground = sceSystemServiceGetAppIdOfRunningBigApp();
 int app_rc = sceKernelGetAppInfo(getpid(), &app);
 ps5log("foreground entitlement query rc=%#x own_app=%#x big_app=%#x title=%.14s",
  app_rc, app.app_id, foreground, app.title_id);
 if (app_rc || foreground <= 0 || app.app_id != (uint32_t)foreground) {
  ps5log("refusing VideoOut outside the current foreground BigApp");
  return NULL;
 }
 ps5log("HideSplashScreen rc=%#x", sceSystemServiceHideSplashScreen());
 int video = sceVideoOutOpen(0xff, 0, 0, NULL);
 ps5log("VideoOut SYSTEM open=%#x", video);
 if (video < 0) return NULL;
 ps5_safety_video(video);
 uint8_t edid[PS5WL_RAW_EDID_BYTES];
 const int edid_rc = video_edid(edid);
 int rc, rate_answer;
 uint64_t rate_token;
 const struct ps5_video_mode mode = video_mode(video, !edid_rc && ps5wl_edid_has_2160p(edid, sizeof(edid)), &rate_answer, &rate_token);
 struct ps5_backend *b = calloc(1, sizeof(*b) + mode.width * sizeof(b->xoff[0]));
 if (!b) {
  rc = ps5_safety_close();
  if (rc) ps5_process_exit(1);
  return NULL;
 }
 atomic_init(&b->stopping, false);
 atomic_init(&b->refresh_mhz, mode.refresh_mhz);
 b->rate_supported = rate_answer;
 b->rate_token = rate_token;
 ps5_direct_init(&b->direct, &(struct ps5_direct_ops){ .ctx = b, .register_set = d_register_set, .unregister_set = d_unregister_set });
 for (int i = 0; i < (int)PS5_VO_GUESTS; i++) b->guest_ref[i] = (struct ps5_guest_ref){ b, i };
 pthread_condattr_t monotonic;
 pthread_condattr_init(&monotonic);
 pthread_condattr_setclock(&monotonic, CLOCK_MONOTONIC);
 pthread_mutex_init(&b->guest_mutex, NULL);
 pthread_cond_init(&b->guest_answered, &monotonic);
 pthread_condattr_destroy(&monotonic);
 ps5_pointer_init(&b->pointer, (uint32_t)mode.width, (uint32_t)mode.height);
 atomic_init(&b->pointer_posted, false);
 b->display = display; b->loop = wl_display_get_event_loop(display);
 PDISP_INIT(b->loop);
 b->video = video;
 b->mode = mode;
 b->memory_size = BUFFER_COUNT * mode.buffer_bytes;
 b->period_ns = ps5_video_period_ns(mode.refresh_mhz);
#if PS5WL_PROFILE
 static const char *const profile_reasons[] = { "event-loop", "input", "render" };
 gpud_profile_init_reasons(&b->profile_main, "ps5wl-main", profile_reasons);
 b->profile_last_main = gpud_profile_now();
#endif
 wlr_backend_init(&b->base, &backend_impl);
 b->base.buffer_caps = WLR_BUFFER_CAP_DATA_PTR | WLR_BUFFER_CAP_SHM | WLR_BUFFER_CAP_HOST_MEMORY;
 for (unsigned i = 0; i < BUFFER_COUNT; ++i)
  pixman_region32_init_rect(&b->stale[i], 0, 0, mode.width, mode.height);
 for (int x = 0; x < mode.width; ++x) b->xoff[x] = (x / 512) * 65536 + tile_offset(x % 512, 0);
 for (unsigned y = 0; y < 128; ++y) b->yoff[y] = tile_offset(0, y);
 struct wlr_output_state state; wlr_output_state_init(&state);
 wlr_output_state_set_custom_mode(&state, mode.width, mode.height, mode.refresh_mhz);
 wlr_output_init(&b->output, &b->base, &output_impl, b->loop, &state);
 wlr_output_state_finish(&state);
 wlr_output_set_name(&b->output, "PS5-TV-1");
 char description[64];
 snprintf(description, sizeof(description), "PS5 VideoOut %dx%d %d.%03d Hz",
  mode.width, mode.height, mode.refresh_mhz / 1000, mode.refresh_mhz % 1000);
 {
  /* The guest's display takes the connected TV's identity from the description (display_id.h); without one the above stays. */
  const bool known = !edid_rc && ps5wl_display_description(edid, sizeof(edid), description, sizeof(description));
  ps5log("VideoOut EDID rc=%#x identity=%s", edid_rc, known ? description : "(unknown: guest shows InnerOS)");
  /* The screen answered and no name came out of it: keep what it answered, to see why. */
  if (!edid_rc && !known)
   for (unsigned at = 0; at < 256; at += 64) {
    char hex[2 * 64 + 1];
    for (unsigned i = 0; i < 64; ++i) snprintf(hex + 2 * i, 3, "%02x", edid[at + i]);
    ps5log("VideoOut EDID bytes %03x: %s", at, hex);
   }
 }
 wlr_output_set_description(&b->output, description);
#if PS5WL_POWER
 ps5_power_refresh("startup");
#endif
#if PS5WL_FLIP_TIMING
 ps5_flip_timing_init(&b->flip_timing);
#endif
 {
  /* The display thread (display_thread.h) owns every SubmitFlip, the idle re-flips, VideoOut recovery, revalidation, the power keepalive and the capture socket. */
  const struct ps5_display_ops ops = {
   .ctx = b, .submit = d_submit, .submitted = d_submitted, .committed = d_committed, .render_handled = d_render_handled,
   .flip_completing = d_flip_completing, .flip_done = d_flip_done, .timer = d_timer, .thread_init = d_thread_init,
   .period_ns = b->period_ns, .idle_lead_ns = PS5WL_IDLE_FLIP_LEAD_NS,
  };
  b->disp = ps5_display_create(&ops);
  if (!b->disp) {
   ps5log("display thread initialization failed errno=%d", errno);
   goto fail;
  }
  ps5_display_timer_set(b->disp, PS5_DT_SYSTEM, SYSTEM_TICK_MS);
#if PS5WL_POWER
  ps5_display_timer_set(b->disp, PS5_DT_POWER, 10000);
#endif
 }
 int64_t pool = sceKernelGetDirectMemorySize(), available_start = -1;
 size_t available = 0;
 rc = sceKernelAvailableDirectMemorySize(0, pool, PS5_SCANOUT_ALIGNMENT, &available_start, &available);
 ps5log("direct pool=%lld available-query rc=%#x start=%#llx bytes=%zu need=%zu",
  (long long)pool, rc, (unsigned long long)available_start, available, b->memory_size);
 /* Full pool rather than MainDirectMemory's application-budget subrange,
  * as in prospero-win pw_videoout_ps5.c and Mesa RADV's PS5 winsys. */
 rc = sceKernelAllocateDirectMemory(0, pool, b->memory_size, PS5_SCANOUT_ALIGNMENT, 12, &b->physical);
 ps5log("VideoOut direct allocate rc=%#x physical=%#lx bytes=%zu", rc, (unsigned long)b->physical, b->memory_size);
 if (rc) goto fail;
 b->allocated = true;
 rc = sceKernelMapDirectMemory(&b->mapping, b->memory_size, 0x33, 0, b->physical, PS5_SCANOUT_ALIGNMENT);
 ps5log("VideoOut direct map rc=%#x address=%p", rc, b->mapping);
 if (rc) goto fail;
 memset(b->mapping, 0, b->memory_size);
 for (unsigned i = 0; i < BUFFER_COUNT; ++i)
  b->buffers[i].data = (char *)b->mapping + i * mode.buffer_bytes;
 rc = sceKernelCreateEqueue(&b->queue, "ps5wl flips");
 ps5log("CreateEqueue rc=%#x queue=%p", rc, (void *)b->queue);
 if (rc) goto fail;
 rc = sceVideoOutAddFlipEvent(b->queue, b->video, NULL);
 ps5log("AddFlipEvent rc=%#x", rc);
 if (rc) goto fail;
 rc = sceVideoOutSetFlipRate(b->video, 0);
 ps5log("SetFlipRate rc=%#x", rc);
 if (rc) goto fail;
 struct ps5_video_attr attr = {0};
 sceVideoOutSetBufferAttribute2(&attr, ps5_vo_pixel_format(PS5_VO_RGBA8), 0, mode.width, mode.height, 0, 0, 0);
 rc = sceVideoOutRegisterBuffers2(b->video, 0, 0, b->buffers, BUFFER_COUNT, &attr, 0, NULL);
 ps5log("VideoOut RegisterBuffers2 rc=%#x format=0x8000000022000000 %dx%d", rc, mode.width, mode.height);
 if (rc) goto fail;
 b->disp_source = wl_event_loop_add_fd(b->loop, ps5_display_event_fd(b->disp), WL_EVENT_READABLE, display_events_ready, b);
 if (!b->disp_source) goto fail;
 b->render_wait = ps5_render_wait_create(render_wait_fn, b, 2000000000ull, render_thread_init);
 if (!b->render_wait) goto fail;
 ps5_render_wait_set_on_done(b->render_wait, d_render_on_done, b);
 b->render_source = wl_event_loop_add_fd(b->loop, ps5_render_wait_fd(b->render_wait), WL_EVENT_READABLE, render_ready, b);
 if (!b->render_source) goto fail;
#if !PS5WL_VIDEOOUT_ONLY
 b->input = ps5_input_create(&b->base, display);
 if (!b->input) goto fail;
 b->capture = ps5_capture_listen_snapshot(mode.width, mode.height, mode.buffer_bytes & ~(size_t)7, scanout_snapshot, scanout_snapshot_pixel, b);
 if (b->capture && !ps5_display_add_fd(b->disp, ps5_capture_fd(b->capture), capture_ready_d, b->capture)) {
  ps5_capture_destroy(b->capture); b->capture = NULL;
 }
 if (!b->capture) ps5log("scanout debug capture unavailable errno=%d", errno);
#endif
 return &b->base;
fail:
 backend_destroy(&b->base); return NULL;
}
