/* Completion of a host-memory render pass off the Wayland dispatch thread.
 *
 * The wlroots Vulkan renderer submits a pass that targets a VideoOut buffer without waiting for it (patch 0005); this module
 * owns the wait.  The dispatch thread submits one job (commit_seq, timeline point) and returns at once; a single worker
 * thread blocks in the caller's wait function (bounded, no polling: it sleeps in vkWaitSemaphores) and then writes one
 * struct ps5_render_done to a pipe whose read end the event loop watches.  Everything that must happen only after the
 * render completed (VideoOut flip, the `done` of a guest scanout image, frame callbacks) runs from that pipe's handler on
 * the dispatch thread, so the order is: submit -> GPU complete -> handler (flip, done, frame callbacks).
 *
 * The caller keeps one job in flight (VideoOut has one flip in flight and a commit is refused while it is pending).
 * ps5_render_wait_post() queues an already-complete result from the dispatch thread (a CPU-rendered frame): the handler
 * sees it exactly like a worker result.  Host-tested by compositor/tests/render-wait-host.c. */
#ifndef PS5WL_RENDER_WAIT_H
#define PS5WL_RENDER_WAIT_H

#include <stdbool.h>
#include <stdint.h>

struct ps5_render_wait;

struct ps5_render_done {
    uint32_t commit_seq;
    int32_t ok; /* 1: the point completed; 0: the wait failed or timed out (the caller decides) */
};

typedef bool (*ps5_render_wait_fn)(void *ctx, uint64_t point, uint64_t timeout_ns);

/* thread_init (may be NULL) runs once on the worker before its first wait. NULL on failure (errno set). */
struct ps5_render_wait *ps5_render_wait_create(ps5_render_wait_fn wait, void *ctx, uint64_t timeout_ns,
                                               void (*thread_init)(void));
int ps5_render_wait_fd(const struct ps5_render_wait *rw);
/* Called on the worker thread when a wait ends, before the result is written to the pipe (ok: the point completed). Set it before the first submit. */
void ps5_render_wait_set_on_done(struct ps5_render_wait *rw, void (*on_done)(void *ctx, uint32_t commit_seq, bool ok), void *ctx);
/* Dispatch thread: hand a submitted render to the worker. False if the previous job has not been picked up yet. */
bool ps5_render_wait_submit(struct ps5_render_wait *rw, uint32_t commit_seq, uint64_t point);
/* Dispatch thread: report a frame that needs no wait (done is delivered through the same pipe). */
bool ps5_render_wait_post(struct ps5_render_wait *rw, uint32_t commit_seq);
/* Dispatch thread: read one result (the fd is non-blocking). False when none is queued. */
bool ps5_render_wait_take(struct ps5_render_wait *rw, struct ps5_render_done *out);
/* Stops and joins the worker (waits for a wait in progress: bounded by the timeout), closes the pipe. */
void ps5_render_wait_destroy(struct ps5_render_wait *rw);

#endif
