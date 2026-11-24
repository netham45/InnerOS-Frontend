/* Unit test of the display-pipe instrumentation module (src/backend/ps5/display_pipe.c) on explicit, fake nanosecond stamps:
 * every stage histogram, the ring, the shm route, the guest-cursor legs, the callback table and the printed line families.
 * The hooks that live in the product (zc_scanout.c, backend.c, ps5wl.c, safety.c) are covered by the zc-scanout-host.c section
 * and by the OFF/ON object check in display-pipe-host.py; this file proves the module arithmetic and the report.
 *
 * Failing mutants (this TEST file only, product code is untouched; each must make the test abort):
 *   -DPDISP_MUTANT_NO_RENDER_END    the render_end hook is removed from the driver (render/cpu/wait/render_done stages vanish)
 *   -DPDISP_MUTANT_NO_FLIP          the flip-complete hook is removed (done->flip, stamp->handled, ring tail, cursor/shm legs vanish)
 *   -DPDISP_MUTANT_SWAP_STAMPS      the present (recv) and frame-event stamps are swapped (a negative span: neg_stamps != 0)
 * Build/run: compositor/tests/display-pipe-host.py (clang, ASAN/UBSAN, -DPS5WL_DISPLAY_PIPE=1). */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef PS5WL_DISPLAY_PIPE
#define PS5WL_DISPLAY_PIPE 1
#endif
#include "display_pipe.h"

#define US 1000ull
#define MS 1000000ull

static char lines[256][512];
static unsigned nlines;
void ps5log(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    if (nlines < 256) vsnprintf(lines[nlines++], sizeof(lines[0]), fmt, ap);
    va_end(ap);
}
static const char *line_with(const char *needle) {
    for (unsigned i = 0; i < nlines; i++) if (strstr(lines[i], needle)) return lines[i];
    return NULL;
}
static unsigned bkt(uint64_t us) { return us ? 64u - (unsigned)__builtin_clzll(us) : 0; }
/* exactly one sample, in the bucket of `us`, with that exact max */
#define ONE(h, us) do { assert((h).n == 1 && (h).b[bkt(us)] == 1 && (h).max_us == (us)); } while (0)

#ifdef PDISP_MUTANT_NO_RENDER_END
#define RENDER_END(t, c) ((void)0)
#else
#define RENDER_END(t, c) pdisp_render_end_at((t), (c))
#endif
#ifdef PDISP_MUTANT_NO_FLIP
#define FLIP(h, s, cs) ((void)0)
#else
#define FLIP(h, s, cs) pdisp_flip_complete_at((h), (s), (cs))
#endif

/* One zero-copy frame; offsets from b: recv +1 ms, frame event +6 ms, render 6.2..10.2 ms (1.5 ms of it on the CPU),
 * commit 10.3, zc listener 10.4, done 10.5, frame callbacks 10.6, flip stamp +26 ms, handled +27 ms. ev < 0: no backend
 * event (wlroots' idle callback). */
static void zc_frame(uint64_t b, uint32_t seq, uint64_t handle, bool is3d, int ev, uint32_t cs) {
    uint64_t t_recv = b + 1 * MS, t_ev = b + 6 * MS;
#ifdef PDISP_MUTANT_SWAP_STAMPS
    uint64_t swap = t_recv; t_recv = t_ev; t_ev = swap;
#endif
    pdisp_zc_present_at(t_recv, seq, handle, is3d);
    if (ev >= 0) pdisp_frame_event_at(t_ev, (unsigned)ev);
    pdisp_output_frame_begin_at(b + 6100 * US);
    pdisp_render_start_at(b + 6200 * US, 1000);
    RENDER_END(b + 10200 * US, 1000 + 1500 * US);
    pdisp_backend_commit_at(b + 10300 * US, cs);
    pdisp_zc_commit_begin_at(b + 10400 * US, cs);
    pdisp_zc_done_at(b + 10500 * US, handle, seq);
    pdisp_output_frame_end_at(b + 10600 * US);
    FLIP(b + 27 * MS, b + 26 * MS, cs);
}

int main(void) {
    const uint64_t B = 100 * MS;
    pdisp_init(NULL);
    assert(bkt(5000) == 13 && bkt(0) == 0 && bkt(1) == 1);
    pdisp_reset_at(B);

    /* 1. a 3D frame announced by a flip_ready event: every stage is the exact span between its two stamps. */
    zc_frame(B, 7, 0x10002, true, PDISP_EV_FLIP_READY, 5);
    const struct pdisp_stats *s = pdisp_stats();
    assert(s->neg_stamps == 0);
    ONE(s->recv_event, 5000);
    ONE(s->event_render, 200);
    ONE(s->render, 4000);
    ONE(s->render_cpu, 1500);
    ONE(s->render_wait, 2500);
    ONE(s->render_done, 300);
    ONE(s->recv_done, 9500);
    ONE(s->done_flip, 15500);
    ONE(s->stamp_handled, 1000);
    ONE(s->flip_lag, 1000);
    assert(s->zc_present[1] == 1 && s->zc_present[0] == 0 && s->zc_done[1] == 1 && s->zc_done_ev[PDISP_EV_FLIP_READY] == 1);
    assert(s->composed[PDISP_EV_FLIP_READY] == 1 && s->flips == 1 && s->flips_composed == 1 && s->flips_idle == 0);
    assert(s->longest_output_frame_ns == 4500 * US);
    puts("3D frame via flip_ready: recv->event 5000, event->render 200, render 4000 (cpu 1500 + wait 2500), render->done 300, recv->done 9500, done->flip 15500, stamp->handled 1000");

    /* 2. a dumb frame with no backend event: the idle callback (event = output_frame entry). */
    zc_frame(B + 100 * MS, 8, 0x20002, false, -1, 6);
    assert(s->zc_present[0] == 1 && s->zc_done[0] == 1 && s->zc_done_ev[PDISP_EV_IDLE] == 1 && s->ev[PDISP_EV_IDLE] == 1);
    assert(s->composed[PDISP_EV_IDLE] == 1 && s->recv_event.n == 2 && s->recv_event.b[bkt(5100)] == 2 && s->recv_event.max_us == 5100);
    puts("dumb frame via the idle callback: counted as idle, recv->event 5100");

    /* 3. an idle flip (no commit): lag only. */
    pdisp_flip_complete_at(B + 300 * MS + 400 * US, B + 300 * MS, 0);
    assert(s->flips == 3 && s->flips_idle == 1 && s->flip_lag.n == 3 && s->stamp_handled.n == 2);
    /* a composed flip with nothing waiting for it is a mismatch, not a frame */
    pdisp_flip_complete_at(B + 310 * MS, B + 309 * MS, 99);
    assert(s->flip_mismatch == 1);

    /* 4. superseded / failed / dropped / overflow bookkeeping, and done for an unknown present. */
    pdisp_zc_superseded(); pdisp_zc_present_failed(); pdisp_zc_present_failed();
    pdisp_zc_present_at(B + 400 * MS, 50, 0x30002, true);
    pdisp_zc_drop(0x30002);
    pdisp_zc_drop(0x30002);                                   /* nothing left to drop */
    pdisp_zc_done_at(B + 401 * MS, 0x99, 1);
    assert(s->zc_superseded == 1 && s->zc_present_failed == 2 && s->zc_dropped == 1 && s->zc_done_unmatched == 1);
    for (unsigned i = 0; i < 17; i++) pdisp_zc_present_at(B + 500 * MS + i * US, 1000 + i, 0x40002 + i, true);
    assert(s->zc_slot_overflow == 1);                         /* 16 slots, the 17th reused the longest-waiting one */
    for (unsigned i = 0; i < 17; i++) pdisp_zc_drop(0x40002 + i);
    puts("superseded/failed/dropped/overflow/unmatched counted; the slot table never leaks");

    /* 5. guest cursor: 3 motions received, 2 applied (one echo), coalesced into one frame; three legs. */
    uint64_t c = B + 600 * MS;
    pdisp_cursor_recv(); pdisp_cursor_recv(); pdisp_cursor_recv();
    pdisp_cursor_applied_at(c + 1 * MS); pdisp_cursor_applied_at(c + 2 * MS);
    pdisp_frame_event_at(c + 4900 * US, PDISP_EV_FLIP_READY);
    pdisp_output_frame_begin_at(c + 4950 * US);
    pdisp_render_start_at(c + 5 * MS, 10);
    RENDER_END(c + 9 * MS, 10 + 2 * MS);
    pdisp_backend_commit_at(c + 9500 * US, 11);
    pdisp_output_frame_end_at(c + 9600 * US);
    FLIP(c + 20 * MS, c + 19 * MS, 11);
#ifndef PDISP_MUTANT_NO_FLIP
    assert(s->cur_recv == 3 && s->cur_applied == 2 && s->cur_frames == 1 && s->cur_coalesce[1] == 1 && s->cur_coalesce_max == 2);
    ONE(s->cur_motion_render, 4000);
    ONE(s->cur_render_commit, 4500);
    ONE(s->cur_commit_flip, 9500);
    ONE(s->cur_total, 18000);
#endif
    puts("cursor: motion->render 4000, render->commit 4500, commit->flip 9500, total 18000; 2 motions coalesced");

    /* 6. shm route: two commits before one frame. */
    uint64_t m = B + 700 * MS;
    pdisp_shm_commit_at(m + 1 * MS); pdisp_shm_commit_at(m + 3 * MS);
    pdisp_frame_event_at(m + 8 * MS, PDISP_EV_FLIP_READY);
    pdisp_output_frame_begin_at(m + 8100 * US);
    pdisp_render_start_at(m + 8200 * US, 0);
    RENDER_END(m + 12200 * US, 0);
    pdisp_backend_commit_at(m + 12300 * US, 12);
    pdisp_output_frame_end_at(m + 12500 * US);
    FLIP(m + 30500 * US, m + 30 * MS, 12);
#ifndef PDISP_MUTANT_NO_FLIP
    assert(s->shm_commits == 2 && s->shm_frames == 1 && s->shm_coalesced == 1);
    ONE(s->shm_recv_event, 7000);
    ONE(s->shm_event_render, 200);
#ifndef PDISP_MUTANT_NO_RENDER_END
    ONE(s->shm_render, 4000);
    ONE(s->shm_render_fcb, 300);
#endif
    ONE(s->shm_recv_fcb, 11500);
    ONE(s->shm_fcb_flip, 17500);
#endif
    puts("shm: recv->event 7000, event->render 200, render 4000, render->frame callback 300, recv->callback 11500, callback->flip 17500");

    /* 7. callbacks by watchdog phase name: nested, only the main thread, longest per name. */
    uint64_t k = B + 800 * MS;
    pdisp_cb_enter_at("wl_display_dispatch", k);
    pdisp_cb_enter_at("output_frame", k + 1 * MS);
    pdisp_cb_enter_at("zc_output_commit", k + 2 * MS);
    pdisp_cb_leave_at(k + 3 * MS);                            /* zc_output_commit 1000 us */
    pdisp_cb_leave_at(k + 6 * MS);                            /* output_frame 5000 us */
    pdisp_cb_enter_at("videoout_flip_ready", k + 7 * MS);
    pdisp_cb_leave_at(k + 7 * MS + 250 * US);
    pdisp_loop_iter(); pdisp_loop_iter();
    assert(s->toplevel_cb == 2 && s->iters == 2);

    /* 8. the report: not before 15 s; every family, each line < 400 chars; the window resets. */
    nlines = 0;
    pdisp_report_at(B + 5 * 1000 * MS, false);
    assert(nlines == 0);
    pdisp_report_at(B + 16 * 1000 * MS, false);
    assert(nlines > 8);
    for (unsigned i = 0; i < nlines; i++) { assert(strlen(lines[i]) < 400); assert(!strncmp(lines[i], "display-pipe ", 13)); }
    const char *loop = line_with("display-pipe loop");
    assert(loop && strstr(loop, "iters=2") && strstr(loop, "toplevel_cb=2") && strstr(loop, "longest_output_frame_us=4650"));
    assert(strstr(loop, "events(flip_ready=") && strstr(loop, "no_render=0") && strstr(loop, "flips=6(composed=5 idle=1"));
    const char *zc = line_with("display-pipe zc presents=");
    assert(zc && strstr(zc, "done=2(3d=1 dumb=1)") && strstr(zc, "superseded=1 present_failed=2 dropped=17 slot_overflow=1"));
    const char *stage = line_with("display-pipe zc-stage");
    assert(stage && strstr(stage, "recv_event n=2") && strstr(stage, "render n=2"));
    assert(line_with("display-pipe zc-flip") && line_with("display-pipe shm commits=2 frames=1 coalesced=1") &&
           line_with("display-pipe cursor recv=3 applied=2 echo=1 frames=1") && line_with("display-pipe cursor-legs") &&
           line_with("display-pipe flip-lag"));
    const char *cb = line_with("display-pipe cb longest_us/n:");
    assert(cb && strstr(cb, "output_frame=5000/1") && strstr(cb, "zc_output_commit=1000/1") && strstr(cb, "videoout_flip_ready=250/1"));
    /* ring: frame seq 7 joins the core's `gpipe f id=7` line; td = done time in CLOCK_MONOTONIC us */
    assert(line_with("[7 3 F 110500 5000 200 4000 300 9500 15500 1000]"));
    assert(line_with("[8 0 I 210500 5100 100 4000 300 9500 15500 1000]"));
    assert(line_with("[1 2 F 812500 7000 200 4000 300 11500 17500 500]"));                          /* the shm frame, local counter 1 */
    puts("report families present, all lines < 400 chars, ring joinable by seq");
    for (unsigned i = 0; i < nlines; i++) printf("  %s\n", lines[i]);
    assert(pdisp_stats()->flips == 0 && pdisp_stats()->recv_event.n == 0);

    /* 9. the ring is bounded to the last 32 frames, oldest dropped. */
    nlines = 0;
    for (unsigned i = 0; i < 40; i++) zc_frame(B + 1000 * MS + i * 100 * MS, 2000 + i, 0x50002, true, PDISP_EV_FLIP_READY, 100 + i);
    pdisp_report_at(B + 20 * 1000 * MS, true);
    assert(line_with("ring last=32") && !line_with("[2007 ") && line_with("[2008 ") && line_with("[2039 "));
    for (unsigned i = 0; i < nlines; i++) assert(strlen(lines[i]) < 400);
    puts("ring keeps the last 32 of 40 frames");

    puts("DISPLAY_PIPE_UNIT PASS");
    return 0;
}
