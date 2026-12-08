/* Display-pipe instrumentation (meson -Ddisplay_pipe=true -> PS5WL_DISPLAY_PIPE=1; default off).
 *
 * The compositor's share of the guest present -> done -> flip pipeline, measured on CLOCK_MONOTONIC (the clock of the core's
 * gpu_now_ns), per zero-copy frame keyed by the present's wire `seq`, per shm-route frame (local counter), per guest cursor
 * motion, plus main-loop figures.  Everything is recorded in static memory (no allocation, no printing) by hooks on the main
 * event-loop thread (the VideoOut flip thread's stamp travels through the flip pipe); one `display-pipe ...` line family is
 * printed every 15 s by a loop timer.
 *
 * The legacy PDISP hooks compile away independently of sampled per-frame capture.
 *
 * Frame lifecycle (hooks in brackets):
 *   present request entry [ZC_PRESENT recv] -> frame event [FRAME_EVENT flip_ready | first, idle is inferred] -> output_frame
 *   [OUTPUT_FRAME_BEGIN] -> build_state [RENDER_START .. RENDER_END] -> backend commit [BACKEND_COMMIT] -> zc commit listener
 *   [ZC_COMMIT_BEGIN, ZC_DONE after the done event is queued] -> frame callbacks [OUTPUT_FRAME_END] -> flip complete
 *   [FLIP_COMPLETE with the flip thread's stamp; the main-thread handling time is taken inside]. */
#ifndef PS5WL_DISPLAY_PIPE_H
#define PS5WL_DISPLAY_PIPE_H

#ifndef PS5WL_DISPLAY_PIPE
#define PS5WL_DISPLAY_PIPE 0
#endif

#if PS5WL_PF
#include <pthread.h>
#include <pthread_np.h>
#include <stdint.h>
#include <time.h>
#include "pf.h"

enum {
#define PF_KIND(name, value, fields) name = value,
#include "pf_kinds_comp.h"
#undef PF_KIND
};

/* Shared by the synchronous VideoOut frame signal and its dispatch-thread listener. */
struct pcomp_frame_event {
    uint64_t t;
    unsigned reason;
};
extern struct pcomp_frame_event pcomp_frame_event;
extern uint64_t (*pcomp_pf_gpu_clock)(uint64_t ticks);

static inline uint64_t pcomp_pf_start(void) {
    const uint64_t tsc = ps5pf_tsc();
    return ps5pf_on_tsc(tsc) ? ps5pf_ns_from_tsc(tsc) : 0;
}
static inline uint64_t pcomp_pf_timespec_ns(const struct timespec *ts) {
    return (uint64_t)ts->tv_sec * UINT64_C(1000000000) + (uint64_t)ts->tv_nsec;
}
static inline uint64_t pcomp_pf_cpu(void) {
    struct timespec ts;
    return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) ? UINT64_MAX : pcomp_pf_timespec_ns(&ts);
}
static inline uint64_t pcomp_pf_cpu_elapsed(uint64_t start) {
    const uint64_t end = pcomp_pf_cpu();
    return start <= end && end != UINT64_MAX ? end - start : UINT64_MAX;
}
static inline uint32_t pcomp_pf_tid(void) {
    /* FreeBSD libthr reads the cached kernel TID from the current pthread. */
    return (uint32_t)pthread_getthreadid_np();
}
#define PCOMP_START(var) const uint64_t var = pcomp_pf_start()
#define PCOMP_AT(kind, stamp, a, b, c) do { \
    const uint64_t pf_t = (stamp); \
    if (ps5pf_sample_contains(pf_t)) ps5pf_rec((kind), pcomp_pf_tid(), pf_t, pf_t, (a), (b), (c)); \
} while (0)
#define PCOMP_EVENT(kind, a, b, c) do { \
    const uint64_t pf_t = pcomp_pf_start(); \
    if (pf_t) ps5pf_rec((kind), pcomp_pf_tid(), pf_t, pf_t, (a), (b), (c)); \
} while (0)
#define PCOMP_END(kind, start, a, b, c) do { \
    const uint64_t pf_t = (start); \
    if (pf_t) ps5pf_rec((kind), pcomp_pf_tid(), pf_t, ps5pf_now_ns(), (a), (b), (c)); \
} while (0)
#else
#define PCOMP_START(var) ((void)0)
#define PCOMP_AT(kind, stamp, a, b, c) ((void)0)
#define PCOMP_EVENT(kind, a, b, c) ((void)0)
#define PCOMP_END(kind, start, a, b, c) ((void)0)
#endif

#if PS5WL_DISPLAY_PIPE

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

struct wl_event_loop;

enum { PDISP_EV_FLIP_READY = 0, PDISP_EV_IDLE = 1, PDISP_EV_FIRST = 2, PDISP_EV_N = 3 };
enum { PDISP_K_DUMB = 0, PDISP_K_3D = 1, PDISP_K_SHM = 2 };

#define PDISP_HB 28u /* log2 microsecond buckets: [0]=0 us, [i]=[2^(i-1), 2^i) us, last = everything above */
struct pdisp_hist { uint32_t b[PDISP_HB]; uint64_t n, max_us; };

struct pdisp_stats { /* one 15 s window; the ring and the longest-callback state live outside it */
    /* zero-copy stage histograms, one sample per presented frame */
    struct pdisp_hist recv_event, event_render, render, render_cpu, render_wait, render_done, recv_done, done_flip, stamp_handled;
    /* every flip */
    struct pdisp_hist flip_lag;
    /* shm route */
    struct pdisp_hist shm_recv_event, shm_event_render, shm_render, shm_render_fcb, shm_recv_fcb, shm_fcb_flip;
    /* guest cursor legs: motion -> render start, render start -> commit, commit -> flip complete, motion -> flip complete */
    struct pdisp_hist cur_motion_render, cur_render_commit, cur_commit_flip, cur_total;
    uint64_t cur_recv, cur_applied, cur_frames, cur_coalesce_max, cur_coalesce[5]; /* motions per frame: 1, 2, 3-4, 5-8, 9+ */
    uint64_t zc_present[2], zc_done[2], zc_done_ev[PDISP_EV_N];
    uint64_t zc_superseded, zc_present_failed, zc_dropped, zc_slot_overflow, zc_done_unmatched, zc_done_outside_frame;
    uint64_t ev[PDISP_EV_N];        /* frame events seen (idle: output_frame without a flip_ready/first_frame event) */
    uint64_t composed[PDISP_EV_N];  /* output_frame calls that built a scene, by event kind */
    uint64_t frames_no_render;      /* output_frame calls that did not need a frame */
    uint64_t flips, flips_composed, flips_idle, flip_lost, flip_mismatch, commit_outside_frame;
    uint64_t shm_commits, shm_frames, shm_coalesced;
    uint64_t iters, toplevel_cb, neg_stamps;
    uint64_t longest_output_frame_ns;
};

uint64_t pdisp_now(void);     /* CLOCK_MONOTONIC ns */
uint64_t pdisp_cpu_now(void); /* CLOCK_THREAD_CPUTIME_ID ns */

/* loop may be NULL (host tests drive pdisp_report_at themselves). */
void pdisp_init(struct wl_event_loop *loop);

void pdisp_zc_present_at(uint64_t t_recv, uint32_t seq, uint64_t handle, bool is_3d);
void pdisp_zc_present_failed(void);
void pdisp_zc_superseded(void);
void pdisp_zc_drop(uint64_t handle);
void pdisp_zc_commit_begin_at(uint64_t t, uint32_t commit_seq);
void pdisp_zc_done_at(uint64_t t, uint64_t handle, uint32_t seq);

void pdisp_frame_event_at(uint64_t t, unsigned kind);
void pdisp_frame_event_end(void);
void pdisp_output_frame_begin_at(uint64_t t);
void pdisp_render_start_at(uint64_t t, uint64_t cpu);
void pdisp_render_end_at(uint64_t t, uint64_t cpu);
void pdisp_output_frame_end_at(uint64_t t);
void pdisp_frame_callbacks_at(uint64_t t, uint32_t commit_seq);
void pdisp_backend_commit_at(uint64_t t, uint32_t commit_seq);
void pdisp_flip_complete_at(uint64_t t_handled, uint64_t stamp_ns, uint32_t commit_seq);
void pdisp_flip_complete_ts(const struct timespec *stamp, uint32_t commit_seq);

void pdisp_cursor_recv(void);
void pdisp_cursor_applied_at(uint64_t t);
void pdisp_shm_commit_at(uint64_t t);
void pdisp_loop_iter(void);
void pdisp_cb_enter_at(const char *name, uint64_t t);
void pdisp_cb_leave_at(uint64_t t);

/* Prints the window (if 15 s have passed, or force) through ps5log and starts the next one. */
void pdisp_report_at(uint64_t now, bool force);
const struct pdisp_stats *pdisp_stats(void);
void pdisp_reset_at(uint64_t now); /* host tests */

#define PDISP_INIT(loop) pdisp_init(loop)
#define PDISP_DECL_NOW(v) const uint64_t v = pdisp_now();
#define PDISP_ZC_PRESENT(t_recv, seq, handle, is_3d) pdisp_zc_present_at((t_recv), (seq), (handle), (is_3d))
#define PDISP_ZC_PRESENT_FAILED() pdisp_zc_present_failed()
#define PDISP_ZC_SUPERSEDED() pdisp_zc_superseded()
#define PDISP_ZC_DROP(handle) pdisp_zc_drop(handle)
#define PDISP_ZC_COMMIT_BEGIN(commit_seq) pdisp_zc_commit_begin_at(pdisp_now(), (commit_seq))
#define PDISP_ZC_DONE(handle, seq) pdisp_zc_done_at(pdisp_now(), (handle), (seq))
#define PDISP_FRAME_EVENT(kind) pdisp_frame_event_at(pdisp_now(), (kind))
#define PDISP_FRAME_EVENT_END() pdisp_frame_event_end()
#define PDISP_OUTPUT_FRAME_BEGIN() pdisp_output_frame_begin_at(pdisp_now())
#define PDISP_RENDER_START() pdisp_render_start_at(pdisp_now(), pdisp_cpu_now())
#define PDISP_RENDER_END() pdisp_render_end_at(pdisp_now(), pdisp_cpu_now())
#define PDISP_OUTPUT_FRAME_END() pdisp_output_frame_end_at(pdisp_now())
#define PDISP_FRAME_CALLBACKS(commit_seq) pdisp_frame_callbacks_at(pdisp_now(), (commit_seq))
#define PDISP_BACKEND_COMMIT(commit_seq) pdisp_backend_commit_at(pdisp_now(), (commit_seq))
#define PDISP_FLIP_COMPLETE(stamp_ptr, commit_seq) pdisp_flip_complete_ts((stamp_ptr), (commit_seq))
#define PDISP_CURSOR_RECV() pdisp_cursor_recv()
#define PDISP_CURSOR_APPLIED() pdisp_cursor_applied_at(pdisp_now())
#define PDISP_SHM_COMMIT(is_guest) do { if (is_guest) pdisp_shm_commit_at(pdisp_now()); } while (0)
#define PDISP_LOOP_ITER() pdisp_loop_iter()
#define PDISP_CB_ENTER(name) pdisp_cb_enter_at((name), pdisp_now())
#define PDISP_CB_LEAVE() pdisp_cb_leave_at(pdisp_now())

#else /* knob off: nothing is compiled in */

#define PDISP_INIT(loop) ((void)0)
#define PDISP_DECL_NOW(v)
#define PDISP_ZC_PRESENT(t_recv, seq, handle, is_3d) ((void)0)
#define PDISP_ZC_PRESENT_FAILED() ((void)0)
#define PDISP_ZC_SUPERSEDED() ((void)0)
#define PDISP_ZC_DROP(handle) ((void)0)
#define PDISP_ZC_COMMIT_BEGIN(commit_seq) ((void)0)
#define PDISP_ZC_DONE(handle, seq) ((void)0)
#define PDISP_FRAME_EVENT(kind) ((void)0)
#define PDISP_FRAME_EVENT_END() ((void)0)
#define PDISP_OUTPUT_FRAME_BEGIN() ((void)0)
#define PDISP_RENDER_START() ((void)0)
#define PDISP_RENDER_END() ((void)0)
#define PDISP_OUTPUT_FRAME_END() ((void)0)
#define PDISP_FRAME_CALLBACKS(commit_seq) ((void)0)
#define PDISP_BACKEND_COMMIT(commit_seq) ((void)0)
#define PDISP_FLIP_COMPLETE(stamp_ptr, commit_seq) ((void)0)
#define PDISP_CURSOR_RECV() ((void)0)
#define PDISP_CURSOR_APPLIED() ((void)0)
#define PDISP_SHM_COMMIT(is_guest) ((void)0)
#define PDISP_LOOP_ITER() ((void)0)
#define PDISP_CB_ENTER(name) ((void)0)
#define PDISP_CB_LEAVE() ((void)0)

#endif
#endif
