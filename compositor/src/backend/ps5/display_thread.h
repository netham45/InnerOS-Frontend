/* The display thread (D): everything about getting a frame onto VideoOut that must not wait for, or be waited for by, the wlroots thread (W).
 *
 * It owns the flip state machine (at most one hardware flip outstanding; a commit that arrives while another flip is in flight is queued
 * and submitted the instant that flip completes), every sceVideoOutSubmitFlip (commit flips, idle re-flips, the re-submit after recovery),
 * the idle re-flip clock (flip_pacing.h), and named timers for the backend's own work (VideoOut recovery, system-event revalidation, the
 * power keepalive) and file descriptors (the scanout capture socket).  The SDK calls sit behind ops, so the policy runs unchanged under
 * compositor/tests/display-thread-host.c with a fake VideoOut whose SubmitFlip blocks for seconds and a W that never answers.
 *
 * Hand-offs (no wlroots object is ever touched here):
 *   W -> D   ps5_display_commit / ps5_display_render_done / ps5_display_run: a message in a short mutex-guarded ring (nothing waits while
 *            holding it) plus an eventfd.  The render-wait worker calls ps5_display_render_done itself, so there is no hop through W
 *            between "render complete" and the flip.  ps5_display_flip_event is the VideoOut event waiter's report.
 *   D -> W   a commit's completion goes through a small ring and an eventfd that W registers on its loop; idle re-flip completions are
 *            coalesced into atomics (D keeps flipping while W is stuck, so nothing may queue per flip).
 *   scalars  enabled, last guest present, hardware-pending, flip count: atomics. */
#ifndef PS5WL_DISPLAY_THREAD_H
#define PS5WL_DISPLAY_THREAD_H

#include <stdbool.h>
#include <stdint.h>

struct ps5_display;

enum ps5_display_timer { PS5_DT_RECOVER, PS5_DT_SYSTEM, PS5_DT_POWER, PS5_DT_COUNT };

struct ps5_display_event {              /* a commit's flip completed */
	uint64_t when_ns;                   /* CLOCK_MONOTONIC time of the VideoOut flip event */
	uint64_t flips;                     /* completed flips including this one */
	unsigned index;                     /* the scanout buffer now on screen */
	uint32_t commit_seq;
};

/* Every hook runs on the display thread; all are optional except submit. */
struct ps5_display_ops {
	void *ctx;
	/* The SDK SubmitFlip (may block for seconds). Nonzero: the handle is bad; the hook must have called ps5_display_set_video_down. */
	int (*submit)(void *ctx, unsigned index, uint64_t flip_id, uint32_t commit_seq, bool idle);
	void (*submitted)(void *ctx, unsigned index, uint32_t commit_seq, bool idle);          /* a flip went to VideoOut */
	void (*committed)(void *ctx, unsigned index, uint32_t commit_seq, bool deferred);      /* a commit was accepted */
	void (*render_handled)(void *ctx, uint32_t commit_seq, bool ok);
	void (*flip_completing)(void *ctx, uint64_t when_ns, bool idle);                       /* before the pacing/flip counters move */
	void (*flip_done)(void *ctx, uint64_t when_ns, bool idle, uint32_t commit_seq, unsigned index, uint64_t flips);
	void (*timer)(void *ctx, enum ps5_display_timer which, uint64_t now_ns);
	void (*thread_init)(void *ctx);
	void (*stopping)(void *ctx);
	uint64_t period_ns, idle_lead_ns;
};

struct ps5_display *ps5_display_create(const struct ps5_display_ops *ops);
int ps5_display_start(struct ps5_display *d);
void ps5_display_stop(struct ps5_display *d);       /* joins the thread */
void ps5_display_destroy(struct ps5_display *d);

/* ---- any thread ---- */
bool ps5_display_commit(struct ps5_display *d, unsigned index, uint32_t commit_seq, bool deferred);
bool ps5_display_render_done(struct ps5_display *d, uint32_t commit_seq, bool ok);
bool ps5_display_flip_event(struct ps5_display *d, uint64_t when_ns);
bool ps5_display_run(struct ps5_display *d, void (*fn)(void *), void *arg);
void ps5_display_guest_present(struct ps5_display *d, uint64_t now_ns);
void ps5_display_set_enabled(struct ps5_display *d, bool enabled);
bool ps5_display_hw_pending(const struct ps5_display *d);
uint64_t ps5_display_flips(const struct ps5_display *d);
/* Before the thread starts: a descriptor the thread serves (the capture socket), until `ready` returns false. */
bool ps5_display_add_fd(struct ps5_display *d, int fd, bool (*ready)(void *), void *arg);

/* ---- the wlroots side ---- */
int ps5_display_event_fd(const struct ps5_display *d);
/* Drains the eventfd; fills `out` with completed commits (returns how many). *idle_completions: idle flips completed since the last call
 * (coalesced), *idle_when_ns the latest; *frame_needed: VideoOut was recovered and the scene should draw. */
unsigned ps5_display_take(struct ps5_display *d, struct ps5_display_event *out, unsigned max, uint64_t *idle_completions,
		uint64_t *idle_when_ns, bool *frame_needed);

/* ---- display thread only (hooks) ---- */
void ps5_display_timer_set(struct ps5_display *d, enum ps5_display_timer which, unsigned delay_ms);
void ps5_display_set_video_down(struct ps5_display *d, bool down);
bool ps5_display_video_down(const struct ps5_display *d);
void ps5_display_recovered(struct ps5_display *d);   /* the handle is usable again: re-submit what was lost, restart the idle flips */
uint64_t ps5_display_hw_since_ns(const struct ps5_display *d);     /* 0: no flip outstanding */
unsigned ps5_display_hw_index(const struct ps5_display *d);
uint32_t ps5_display_hw_commit_seq(const struct ps5_display *d);
bool ps5_display_commit_queued(const struct ps5_display *d);
int ps5_display_queued_index(const struct ps5_display *d);   /* -1: nothing queued */
/* Wakes W's event descriptor with nothing to take: it looks at what the hooks published. */
void ps5_display_wake(struct ps5_display *d);
unsigned ps5_display_displayed(const struct ps5_display *d);
uint64_t ps5_display_period_ns(const struct ps5_display *d);
void ps5_display_set_period(struct ps5_display *d, uint64_t period_ns);   /* the display's refresh rate changed */
uint64_t ps5_display_last_flip_ns(const struct ps5_display *d);
/* Time of the last ps5_display_guest_present (0: none). */
uint64_t ps5_display_last_guest_present_ns(const struct ps5_display *d);

#endif
