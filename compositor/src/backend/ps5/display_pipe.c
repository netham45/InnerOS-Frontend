/* Display-pipe instrumentation: see display_pipe.h.  Compiled only with -Ddisplay_pipe=true.
 * All state is static and touched only by the main event-loop thread (hooks) -- the VideoOut flip thread hands its stamp over
 * through the flip pipe -- so there is nothing to lock and nothing to allocate.  Time 0 means "stage not recorded". */
#include "display_pipe.h"

#if PS5WL_DISPLAY_PIPE

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <wayland-server-core.h>
#include "ps5log.h"

#define ZC_SLOTS 16u
#define RING_N 32u
#define CB_N 48u
#define STK_N 16u
#define WINDOW_NS 15000000000ull
#define PER_LINE 3u
#define LINE_MAX 400u

enum { S_FREE = 0, S_PRESENTED, S_DONE };

struct slot {
    uint8_t state, kind;
    uint32_t seq;
    uint64_t handle, t_recv, t_done;
};

/* One output_frame, or the snapshot of it taken at the backend commit. */
struct frame {
    bool active, rendered;
    uint8_t ev;
    uint64_t t_begin, t_event, t_rs, t_re, cpu_start, cpu_ns, t_fcb;
    uint32_t cn;                    /* guest cursor motions drawn by this frame */
    uint64_t t_motion;              /* first of them */
    uint32_t shm_n;                 /* shm-route commits served by this frame */
    uint64_t shm_recv;              /* first of them */
};

/* The composed frame whose hardware flip has not completed (VideoOut has at most one in flight). */
struct flight {
    bool valid, outside;
    uint32_t commit_seq, mask;
    uint64_t t_submit, t_commit;
    struct frame f;
};

struct ring_e {
    uint32_t seq;
    uint8_t kind, ev;
    uint64_t td_us;
    int64_t d[7]; /* recv->event, event->render_start, render, render_end->done, recv->done, done->flip, stamp->handled; -1 absent */
};

struct cb { const char *name; uint64_t max_ns, n; };

static struct pdisp_stats st;
static struct slot slots[ZC_SLOTS];
static struct frame cur;
static struct flight fl;
static struct { bool valid; uint64_t t; uint8_t kind; } ev;
static struct { uint32_t n; uint64_t t_first; } cm, shm;
static struct ring_e ring[RING_N];
static unsigned ring_head, ring_count;
static uint32_t shm_id;
static struct cb cbs[CB_N];
static unsigned cb_n;
static struct { const char *name; uint64_t t; } stk[STK_N];
static unsigned depth;
static bool loop_marker;
static uint64_t win_start;
static pthread_t main_thread;
static bool main_set;
static struct wl_event_source *timer;

uint64_t pdisp_now(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
uint64_t pdisp_cpu_now(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t)) return 0;
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void hist_add_us(struct pdisp_hist *h, uint64_t us) {
    unsigned i = us ? 64u - (unsigned)__builtin_clzll(us) : 0;
    if (i >= PDISP_HB) i = PDISP_HB - 1;
    h->b[i]++; h->n++;
    if (us > h->max_us) h->max_us = us;
}
/* Adds b - a (us) when both stamps exist; a stamp pair in the wrong order is a bug in the instrumentation, counted. */
static bool span(struct pdisp_hist *h, uint64_t a, uint64_t b) {
    if (!a || !b) return false;
    if (b < a) { st.neg_stamps++; return false; }
    hist_add_us(h, (b - a) / 1000);
    return true;
}
static int64_t us_between(uint64_t a, uint64_t b) {
    return (!a || !b || b < a) ? -1 : (int64_t)((b - a) / 1000);
}

static void ring_push(const struct ring_e *e) {
    ring[ring_head] = *e;
    ring_head = (ring_head + 1) % RING_N;
    if (ring_count < RING_N) ring_count++;
}

void pdisp_reset_at(uint64_t now) {
    memset(&st, 0, sizeof(st));
    memset(slots, 0, sizeof(slots));
    memset(&cur, 0, sizeof(cur));
    memset(&fl, 0, sizeof(fl));
    memset(&ev, 0, sizeof(ev));
    memset(&cm, 0, sizeof(cm));
    memset(&shm, 0, sizeof(shm));
    memset(ring, 0, sizeof(ring));
    ring_head = ring_count = 0;
    shm_id = 0;
    memset(cbs, 0, sizeof(cbs));
    cb_n = 0; depth = 0; loop_marker = false;
    win_start = now;
}

static int timer_cb(void *data) {
    (void)data;
    pdisp_report_at(pdisp_now(), true);
    wl_event_source_timer_update(timer, 15000);
    return 0;
}

void pdisp_init(struct wl_event_loop *loop) {
    pdisp_reset_at(pdisp_now());
    main_thread = pthread_self();
    main_set = true;
    if (loop && !timer) {
        timer = wl_event_loop_add_timer(loop, timer_cb, NULL);
        if (timer) wl_event_source_timer_update(timer, 15000);
    }
}

/* ---------------- zero-copy route ---------------- */

void pdisp_zc_present_at(uint64_t t_recv, uint32_t seq, uint64_t handle, bool is_3d) {
    struct slot *s = NULL, *oldest = NULL;
    for (unsigned i = 0; i < ZC_SLOTS; i++) {
        if (slots[i].state == S_FREE) { s = &slots[i]; break; }
        if (slots[i].state == S_PRESENTED && (!oldest || slots[i].t_recv < oldest->t_recv)) oldest = &slots[i];
    }
    if (!s) {                       /* table full: reuse the longest-waiting presented frame (never leaks) */
        st.zc_slot_overflow++;
        if (!oldest) return;
        s = oldest;
    }
    *s = (struct slot){.state = S_PRESENTED, .kind = is_3d ? PDISP_K_3D : PDISP_K_DUMB, .seq = seq, .handle = handle, .t_recv = t_recv};
    st.zc_present[is_3d ? 1 : 0]++;
}
void pdisp_zc_present_failed(void) { st.zc_present_failed++; }
void pdisp_zc_superseded(void) { st.zc_superseded++; }
void pdisp_zc_drop(uint64_t handle) {
    for (unsigned i = 0; i < ZC_SLOTS; i++)
        if (slots[i].state == S_PRESENTED && slots[i].handle == handle) {
            slots[i].state = S_FREE;
            st.zc_dropped++;
        }
}

/* ---------------- frame events / output_frame ---------------- */

void pdisp_frame_event_at(uint64_t t, unsigned kind) {
    if (kind >= PDISP_EV_N) kind = PDISP_EV_FLIP_READY;
    ev.valid = true; ev.t = t; ev.kind = (uint8_t)kind;
    st.ev[kind]++;
}
void pdisp_frame_event_end(void) { ev.valid = false; }

void pdisp_output_frame_begin_at(uint64_t t) {
    memset(&cur, 0, sizeof(cur));
    cur.active = true;
    cur.t_begin = t;
    if (ev.valid) { cur.t_event = ev.t; cur.ev = ev.kind; ev.valid = false; }
    else { cur.t_event = t; cur.ev = PDISP_EV_IDLE; st.ev[PDISP_EV_IDLE]++; } /* wlroots' idle callback: no backend hook sees it */
}
void pdisp_render_start_at(uint64_t t, uint64_t cpu) {
    if (!cur.active) return;
    cur.rendered = true;
    cur.t_rs = t; cur.cpu_start = cpu;
    st.composed[cur.ev]++;
    cur.cn = cm.n; cur.t_motion = cm.t_first; cm.n = 0; cm.t_first = 0;
    cur.shm_n = shm.n; cur.shm_recv = shm.t_first; shm.n = 0; shm.t_first = 0;
}
void pdisp_render_end_at(uint64_t t, uint64_t cpu) {
    if (!cur.active || !cur.rendered) return;
    cur.t_re = t;
    cur.cpu_ns = cpu > cur.cpu_start ? cpu - cur.cpu_start : 0;
}
void pdisp_output_frame_end_at(uint64_t t) {
    if (!cur.active) return;
    if (t > cur.t_begin && t - cur.t_begin > st.longest_output_frame_ns) st.longest_output_frame_ns = t - cur.t_begin;
    if (!cur.rendered) st.frames_no_render++;
    else if (fl.valid && fl.f.t_begin == cur.t_begin) fl.f.t_fcb = t; /* wlr_scene_output_send_frame_done just ran */
    cur.active = false;
}
/* The frame callbacks of commit `commit_seq` went out after its render completed (they are no longer sent inside output_frame). */
void pdisp_frame_callbacks_at(uint64_t t, uint32_t commit_seq) {
    if (fl.valid && fl.commit_seq == commit_seq && fl.f.rendered) fl.f.t_fcb = t;
}

/* ---------------- commit / done / flip ---------------- */

static void fl_finalize(uint64_t stamp, uint64_t handled, bool lost);

static void fl_ensure(uint32_t commit_seq) {
    if (fl.valid && fl.commit_seq == commit_seq) return;
    if (fl.valid) { st.flip_lost++; fl_finalize(0, 0, true); }
    memset(&fl, 0, sizeof(fl));
    fl.valid = true;
    fl.commit_seq = commit_seq;
    fl.f = cur;
    fl.outside = !cur.active;
    if (fl.outside) st.commit_outside_frame++;
}
void pdisp_backend_commit_at(uint64_t t, uint32_t commit_seq) {
    fl_ensure(commit_seq);
    fl.t_submit = t;
}
void pdisp_zc_commit_begin_at(uint64_t t, uint32_t commit_seq) {
    fl_ensure(commit_seq);
    fl.t_commit = t;
}
void pdisp_zc_done_at(uint64_t t, uint64_t handle, uint32_t seq) {
    struct slot *s = NULL;
    unsigned idx = 0;
    for (unsigned i = 0; i < ZC_SLOTS; i++)
        if (slots[i].state == S_PRESENTED && slots[i].handle == handle && slots[i].seq == seq) { s = &slots[i]; idx = i; break; }
    if (!s) { st.zc_done_unmatched++; return; }
    if (!fl.valid) fl_ensure(0);
    s->state = S_DONE;
    s->t_done = t;
    fl.mask |= 1u << idx;
    const struct frame *f = &fl.f;
    st.zc_done[s->kind == PDISP_K_3D ? 1 : 0]++;
    span(&st.recv_done, s->t_recv, t);
    if (!f->rendered) { st.zc_done_outside_frame++; return; }
    st.zc_done_ev[f->ev]++;
    span(&st.recv_event, s->t_recv, f->t_event);
    span(&st.event_render, f->t_event, f->t_rs);
    if (span(&st.render, f->t_rs, f->t_re)) {
        const uint64_t wall = f->t_re - f->t_rs;
        hist_add_us(&st.render_cpu, f->cpu_ns / 1000);
        hist_add_us(&st.render_wait, (wall > f->cpu_ns ? wall - f->cpu_ns : 0) / 1000);
    }
    span(&st.render_done, f->t_re, t);
}

static uint32_t bucket_of_motions(uint32_t n) { return n <= 2 ? n - 1 : n <= 4 ? 2 : n <= 8 ? 3 : 4; }

static void fl_finalize(uint64_t stamp, uint64_t handled, bool lost) {
    const struct frame *f = &fl.f;
    const uint64_t tc = fl.t_submit ? fl.t_submit : fl.t_commit;
    for (unsigned i = 0; i < ZC_SLOTS; i++) {
        if (!(fl.mask & (1u << i)) || slots[i].state != S_DONE) continue;
        struct slot *s = &slots[i];
        struct ring_e e = {.seq = s->seq, .kind = s->kind, .ev = f->rendered ? f->ev : 3, .td_us = s->t_done / 1000};
        e.d[0] = us_between(s->t_recv, f->t_event);
        e.d[1] = us_between(f->t_event, f->t_rs);
        e.d[2] = us_between(f->t_rs, f->t_re);
        e.d[3] = us_between(f->t_re, s->t_done);
        e.d[4] = us_between(s->t_recv, s->t_done);
        e.d[5] = lost ? -1 : us_between(s->t_done, stamp);
        e.d[6] = lost ? -1 : us_between(stamp, handled);
        if (!lost) {
            span(&st.done_flip, s->t_done, stamp);
            span(&st.stamp_handled, stamp, handled);
        }
        ring_push(&e);
        s->state = S_FREE;
    }
    if (f->cn && f->rendered && !lost) {
        span(&st.cur_motion_render, f->t_motion, f->t_rs);
        span(&st.cur_render_commit, f->t_rs, tc);
        span(&st.cur_commit_flip, tc, stamp);
        span(&st.cur_total, f->t_motion, stamp);
        st.cur_frames++;
        st.cur_coalesce[bucket_of_motions(f->cn)]++;
        if (f->cn > st.cur_coalesce_max) st.cur_coalesce_max = f->cn;
    }
    if (f->shm_n && f->rendered && !lost) {
        span(&st.shm_recv_event, f->shm_recv, f->t_event);
        span(&st.shm_event_render, f->t_event, f->t_rs);
        span(&st.shm_render, f->t_rs, f->t_re);
        span(&st.shm_render_fcb, f->t_re, f->t_fcb);
        span(&st.shm_recv_fcb, f->shm_recv, f->t_fcb);
        span(&st.shm_fcb_flip, f->t_fcb, stamp);
        st.shm_frames++;
        st.shm_coalesced += f->shm_n - 1;
        struct ring_e e = {.seq = ++shm_id, .kind = PDISP_K_SHM, .ev = f->ev, .td_us = f->t_fcb / 1000};
        e.d[0] = us_between(f->shm_recv, f->t_event);
        e.d[1] = us_between(f->t_event, f->t_rs);
        e.d[2] = us_between(f->t_rs, f->t_re);
        e.d[3] = us_between(f->t_re, f->t_fcb);
        e.d[4] = us_between(f->shm_recv, f->t_fcb);
        e.d[5] = us_between(f->t_fcb, stamp);
        e.d[6] = us_between(stamp, handled);
        ring_push(&e);
    }
    memset(&fl, 0, sizeof(fl));
}

void pdisp_flip_complete_at(uint64_t t_handled, uint64_t stamp_ns, uint32_t commit_seq) {
    st.flips++;
    span(&st.flip_lag, stamp_ns, t_handled);
    if (!commit_seq) { st.flips_idle++; return; }
    st.flips_composed++;
    if (fl.valid && fl.commit_seq == commit_seq) fl_finalize(stamp_ns, t_handled, false);
    else st.flip_mismatch++;
}
void pdisp_flip_complete_ts(const struct timespec *stamp, uint32_t commit_seq) {
    const uint64_t s = (uint64_t)stamp->tv_sec * 1000000000ull + (uint64_t)stamp->tv_nsec;
    pdisp_flip_complete_at(pdisp_now(), s, commit_seq);
}

/* ---------------- cursor / shm / loop / callbacks ---------------- */

void pdisp_cursor_recv(void) { st.cur_recv++; }
void pdisp_cursor_applied_at(uint64_t t) {
    st.cur_applied++;
    if (!cm.n) cm.t_first = t;
    cm.n++;
}
void pdisp_shm_commit_at(uint64_t t) {
    st.shm_commits++;
    if (!shm.n) shm.t_first = t;
    shm.n++;
}
void pdisp_loop_iter(void) { st.iters++; }

static void cb_record(const char *name, uint64_t ns) {
    struct cb *c = NULL;
    for (unsigned i = 0; i < cb_n; i++) if (cbs[i].name == name) { c = &cbs[i]; break; }
    if (!c) for (unsigned i = 0; i < cb_n; i++) if (cbs[i].name && name && !strcmp(cbs[i].name, name)) { c = &cbs[i]; break; }
    if (!c) {
        if (cb_n == CB_N) return;
        c = &cbs[cb_n++];
        c->name = name;
    }
    c->n++;
    if (ns > c->max_ns) c->max_ns = ns;
}
void pdisp_cb_enter_at(const char *name, uint64_t t) {
    if (!main_set || !pthread_equal(pthread_self(), main_thread)) return;
    const bool is_loop = depth == 0 && name && !strcmp(name, "wl_display_dispatch");
    if (is_loop) loop_marker = true;
    else if (depth <= (loop_marker ? 1u : 0u)) st.toplevel_cb++;
    if (depth < STK_N) { stk[depth].name = name; stk[depth].t = t; }
    depth++;
}
void pdisp_cb_leave_at(uint64_t t) {
    if (!main_set || !pthread_equal(pthread_self(), main_thread) || !depth) return;
    depth--;
    if (depth < STK_N && stk[depth].name && t >= stk[depth].t) cb_record(stk[depth].name, t - stk[depth].t);
    if (!depth) loop_marker = false;
}

const struct pdisp_stats *pdisp_stats(void) { return &st; }

/* ---------------- report ---------------- */

struct line { char b[LINE_MAX]; size_t n; };
static void ap(struct line *l, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    int w = vsnprintf(l->b + l->n, sizeof(l->b) - l->n, fmt, args);
    va_end(args);
    if (w > 0) l->n += (size_t)w;
    if (l->n >= sizeof(l->b)) l->n = sizeof(l->b) - 1;
}
static void flush(struct line *l) { ps5log("%s", l->b); l->n = 0; l->b[0] = 0; }

static uint64_t pct_bound(const struct pdisp_hist *h, uint64_t target) {
    uint64_t seen = 0;
    for (unsigned i = 0; i < PDISP_HB; i++) {
        seen += h->b[i];
        if (seen >= target) return i ? (1ull << i) : 1;
    }
    return h->max_us + 1;
}
/* p50/p99 are log2-bucket upper bounds: "p50<1024" means the median is below 1024 us. max is exact. */
static void ap_hist(struct line *l, const char *name, const struct pdisp_hist *h) {
    if (!h->n) { ap(l, " %s n=0", name); return; }
    ap(l, " %s n=%llu p50<%llu p99<%llu max=%llu", name, (unsigned long long)h->n,
       (unsigned long long)pct_bound(h, (h->n + 1) / 2), (unsigned long long)pct_bound(h, (h->n * 99 + 99) / 100),
       (unsigned long long)h->max_us);
}
#define U(x) ((unsigned long long)(x))

void pdisp_report_at(uint64_t now, bool force) {
    if (!win_start) win_start = now;
    if (!force && now - win_start < WINDOW_NS) return;
    const uint64_t win_ms = now > win_start ? (now - win_start) / 1000000ull : 0;
    struct line l = {0};
    ap(&l, "display-pipe loop win_ms=%llu iters=%llu iters_per_s=%llu toplevel_cb=%llu longest_output_frame_us=%llu "
           "frames(composed flip_ready=%llu idle=%llu first=%llu no_render=%llu) events(flip_ready=%llu idle=%llu first=%llu) "
           "flips=%llu(composed=%llu idle=%llu lost=%llu mismatch=%llu) commits_outside_frame=%llu neg_stamps=%llu",
       U(win_ms), U(st.iters), U(win_ms ? st.iters * 1000 / win_ms : 0), U(st.toplevel_cb), U(st.longest_output_frame_ns / 1000),
       U(st.composed[0]), U(st.composed[1]), U(st.composed[2]), U(st.frames_no_render), U(st.ev[0]), U(st.ev[1]), U(st.ev[2]),
       U(st.flips), U(st.flips_composed), U(st.flips_idle), U(st.flip_lost), U(st.flip_mismatch), U(st.commit_outside_frame),
       U(st.neg_stamps));
    flush(&l);
    ap(&l, "display-pipe zc presents=%llu(3d=%llu dumb=%llu) done=%llu(3d=%llu dumb=%llu) done_by_event(flip_ready=%llu idle=%llu first=%llu) "
           "superseded=%llu present_failed=%llu dropped=%llu slot_overflow=%llu done_unmatched=%llu done_outside_frame=%llu",
       U(st.zc_present[0] + st.zc_present[1]), U(st.zc_present[1]), U(st.zc_present[0]), U(st.zc_done[0] + st.zc_done[1]),
       U(st.zc_done[1]), U(st.zc_done[0]), U(st.zc_done_ev[0]), U(st.zc_done_ev[1]), U(st.zc_done_ev[2]), U(st.zc_superseded),
       U(st.zc_present_failed), U(st.zc_dropped), U(st.zc_slot_overflow), U(st.zc_done_unmatched), U(st.zc_done_outside_frame));
    flush(&l);
    ap(&l, "display-pipe zc-stage(us)");
    ap_hist(&l, "recv_event", &st.recv_event);
    ap_hist(&l, "event_render", &st.event_render);
    ap_hist(&l, "render", &st.render);
    ap_hist(&l, "render_done", &st.render_done);
    ap_hist(&l, "recv_done", &st.recv_done);
    flush(&l);
    ap(&l, "display-pipe zc-flip(us)");
    ap_hist(&l, "done_flip", &st.done_flip);
    ap_hist(&l, "stamp_handled", &st.stamp_handled);
    ap_hist(&l, "render_cpu", &st.render_cpu);
    ap_hist(&l, "render_wait_est", &st.render_wait);
    flush(&l);
    ap(&l, "display-pipe flip-lag(us, every flip)");
    ap_hist(&l, "stamp_handled", &st.flip_lag);
    flush(&l);
    ap(&l, "display-pipe shm commits=%llu frames=%llu coalesced=%llu (us)", U(st.shm_commits), U(st.shm_frames), U(st.shm_coalesced));
    ap_hist(&l, "recv_event", &st.shm_recv_event);
    ap_hist(&l, "event_render", &st.shm_event_render);
    ap_hist(&l, "render", &st.shm_render);
    ap_hist(&l, "render_fcb", &st.shm_render_fcb);
    ap_hist(&l, "recv_fcb", &st.shm_recv_fcb);
    flush(&l);
    ap(&l, "display-pipe shm-flip(us)");
    ap_hist(&l, "fcb_flip", &st.shm_fcb_flip);
    flush(&l);
    ap(&l, "display-pipe cursor recv=%llu applied=%llu echo=%llu frames=%llu motions_per_frame(1=%llu 2=%llu 3-4=%llu 5-8=%llu 9+=%llu max=%llu) (us)",
       U(st.cur_recv), U(st.cur_applied), U(st.cur_recv - st.cur_applied), U(st.cur_frames), U(st.cur_coalesce[0]),
       U(st.cur_coalesce[1]), U(st.cur_coalesce[2]), U(st.cur_coalesce[3]), U(st.cur_coalesce[4]), U(st.cur_coalesce_max));
    flush(&l);
    ap(&l, "display-pipe cursor-legs(us)");
    ap_hist(&l, "motion_render", &st.cur_motion_render);
    ap_hist(&l, "render_commit", &st.cur_render_commit);
    ap_hist(&l, "commit_flip", &st.cur_commit_flip);
    ap_hist(&l, "total", &st.cur_total);
    flush(&l);
    /* longest single callback per name (watchdog phase names), this window, top 6 by max */
    bool used[CB_N] = {0};
    ap(&l, "display-pipe cb longest_us/n:");
    for (unsigned k = 0; k < 6; k++) {
        int best = -1;
        for (unsigned i = 0; i < cb_n; i++)
            if (!used[i] && cbs[i].n && (best < 0 || cbs[i].max_ns > cbs[best].max_ns)) best = (int)i;
        if (best < 0) break;
        used[best] = true;
        ap(&l, " %s=%llu/%llu", cbs[best].name ? cbs[best].name : "?", U(cbs[best].max_ns / 1000), U(cbs[best].n));
    }
    flush(&l);
    /* ring: the last frames (oldest first), joinable with the core's `gpipe f id=<seq>` lines; td = t_done on CLOCK_MONOTONIC us.
     * k: 3=3D 0=dumb 2=shm; e: F=flip_ready I=idle S=first_frame -=outside output_frame; us fields: rf recv->event, er
     * event->render_start, rn render, rd render_end->done, tot recv->done, df done->flip, fh flip stamp->main-thread handled. */
    ap(&l, "display-pipe ring last=%u (seq k e td rf er rn rd tot df fh)", ring_count);
    flush(&l);
    static const char evc[4] = {'F', 'I', 'S', '-'};
    const unsigned first = (ring_head + RING_N - ring_count) % RING_N;
    for (unsigned i = 0; i < ring_count; i++) {
        const struct ring_e *e = &ring[(first + i) % RING_N];
        if (i % PER_LINE == 0) ap(&l, "display-pipe ring");
        ap(&l, " [%u %u %c %llu", e->seq, e->kind == PDISP_K_3D ? 3u : (unsigned)e->kind, evc[e->ev & 3], U(e->td_us));
        for (unsigned k = 0; k < 7; k++) {
            if (e->d[k] < 0) ap(&l, " -");
            else ap(&l, " %lld", (long long)e->d[k]);
        }
        ap(&l, "]");
        if (i % PER_LINE == PER_LINE - 1 || i + 1 == ring_count) flush(&l);
    }
    memset(&st, 0, sizeof(st));
    for (unsigned i = 0; i < cb_n; i++) { cbs[i].max_ns = 0; cbs[i].n = 0; }
    win_start = now;
}

#endif
