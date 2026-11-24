/* The render wait moved off the Wayland dispatch thread (src/backend/ps5/render_wait.c), on a real libwayland event loop.
 *
 * Model of one composed frame on the PS5 compositor: the dispatch thread submits a render that the GPU completes `R` ms later,
 * then VideoOut must be flipped and the guest image answered (`done`) only after the render completed.  A 4 ms timer stands
 * in for everything else the same thread must serve (input poll, Wayland requests, the flip pipe, the watchdog heartbeat); its
 * largest gap is the dispatch starvation.
 *
 *   before (the old renderer): the dispatch thread sleeps in the wait inside output_frame -> gap >= R
 *   after  (render_wait.c)   : a worker sleeps in the wait, the pipe handler flips and answers -> gap stays ~4 ms
 *
 * The GPU is modelled as a deadline the waiter sleeps to (clock_nanosleep: blocked in the kernel, no polling), the same
 * kind of wait vkWaitSemaphores is.  Failing mutant (this TEST file only; it must abort the test):
 *   -DRW_MUTANT_INLINE_WAIT   the old behaviour: the dispatch thread performs the wait itself.
 * Build/run: compositor/tests/render-wait-host.py. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include "render_wait.h"

#define MS 1000000ull
static uint64_t now_ns(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static void sleep_until(uint64_t ns) {
    struct timespec t = { .tv_sec = (time_t)(ns / 1000000000ull), .tv_nsec = (long)(ns % 1000000000ull) };
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL) == EINTR) {}
}

/* the fake timeline: point -> the instant the "GPU" finishes it */
static uint64_t gpu_deadline[1024];
static bool fake_wait(void *ctx, uint64_t point, uint64_t timeout_ns) {
    (void)ctx; (void)timeout_ns;
    sleep_until(gpu_deadline[point]);
    return point != 999; /* 999: a wait that fails (device lost / timeout) */
}

static struct wl_event_loop *loop;
static struct ps5_render_wait *rw;
static struct wl_event_source *tick_src, *frame_src;
static uint64_t last_tick, max_gap, tick_n;
static uint64_t gaps[4096]; static unsigned gap_n;
struct frame { uint64_t submit, flip, done, deadline; uint32_t seq; bool ok; };
static struct frame frames[64];
static unsigned frame_i, frames_total, frame_period_ms, render_ms;
static bool finished;

static int tick(void *data) {
    (void)data;
    const uint64_t t = now_ns();
    if (last_tick) {
        const uint64_t gap = t - last_tick;
        if (gap > max_gap) max_gap = gap;
        if (gap_n < 4096) gaps[gap_n++] = gap;
    }
    last_tick = t; tick_n++;
    wl_event_source_timer_update(tick_src, 4);
    return 0;
}

/* "flip + done": what backend.c render_ready() and ps5_zc_scanout_render_complete() do after the render completed */
static void flip_and_done(struct frame *f, bool ok) {
    f->flip = now_ns();
    f->done = now_ns();
    f->ok = ok;
    assert(f->flip >= f->deadline);   /* never before the GPU finished */
}

static int render_ready(int fd, uint32_t mask, void *data) {
    (void)fd; (void)mask; (void)data;
    struct ps5_render_done d;
    while (ps5_render_wait_take(rw, &d)) {
        struct frame *f = &frames[d.commit_seq - 1];
        flip_and_done(f, d.ok);
        if (d.commit_seq == frames_total) finished = true;
    }
    return 0;
}

/* output_frame: build the scene, submit the render, (before) wait for it / (after) hand it to the worker */
static int frame_timer(void *data) {
    (void)data;
    if (frame_i >= frames_total) return 0;
    struct frame *f = &frames[frame_i];
    f->seq = ++frame_i;
    f->submit = now_ns();
    f->deadline = f->submit + (uint64_t)render_ms * MS;
    gpu_deadline[f->seq] = f->deadline;
#ifdef RW_MUTANT_INLINE_WAIT
    fake_wait(NULL, f->seq, 0);                 /* the dispatch thread sleeps in the wait: the old behaviour */
    flip_and_done(f, true);
    if (f->seq == frames_total) finished = true;
#else
    assert(ps5_render_wait_submit(rw, f->seq, f->seq));
#endif
    if (frame_i < frames_total) wl_event_source_timer_update(frame_src, (int)frame_period_ms);
    return 0;
}

static unsigned pct_us(unsigned n_pct) {
    /* n_pct-th percentile of the tick gaps, in us (insertion sort of a small array) */
    for (unsigned i = 1; i < gap_n; i++) { uint64_t v = gaps[i]; unsigned j = i; while (j && gaps[j - 1] > v) { gaps[j] = gaps[j - 1]; j--; } gaps[j] = v; }
    return gap_n ? (unsigned)(gaps[(gap_n - 1) * n_pct / 100] / 1000) : 0;
}

static void run_case(unsigned r_ms, uint64_t *max_gap_out, uint64_t *latency_out) {
    memset(frames, 0, sizeof(frames));
    frame_i = 0; frames_total = 8; frame_period_ms = 60; render_ms = r_ms; finished = false;
    max_gap = 0; last_tick = 0; tick_n = 0; gap_n = 0;
    struct rusage ru0, ru1; getrusage(RUSAGE_SELF, &ru0);
    const uint64_t t0 = now_ns();
    wl_event_source_timer_update(tick_src, 4);
    wl_event_source_timer_update(frame_src, 10);
    while (!finished) wl_event_loop_dispatch(loop, 100);
    const uint64_t wall = now_ns() - t0;
    getrusage(RUSAGE_SELF, &ru1);
    wl_event_source_timer_update(tick_src, 0);
    wl_event_source_timer_update(frame_src, 0);
    while (wl_event_loop_dispatch(loop, 0) > 0) {}
    uint64_t lat_max = 0;
    for (unsigned i = 0; i < frames_total; i++) {
        const struct frame *f = &frames[i];
        assert(f->ok && f->done >= f->flip && f->flip >= f->deadline);
        const uint64_t lat = f->done - f->submit;
        assert(lat >= (uint64_t)r_ms * MS);       /* done only after the render completed */
        if (lat > lat_max) lat_max = lat;
    }
    const double cpu_ms = (double)((ru1.ru_utime.tv_sec - ru0.ru_utime.tv_sec) * 1000000 + (ru1.ru_utime.tv_usec - ru0.ru_utime.tv_usec) +
        (ru1.ru_stime.tv_sec - ru0.ru_stime.tv_sec) * 1000000 + (ru1.ru_stime.tv_usec - ru0.ru_stime.tv_usec)) / 1000.0;
    printf("  render %2u ms: max dispatch gap %6.2f ms  p99 %5.2f ms  (4 ms timer, %llu ticks)  submit->done max %6.2f ms  process CPU %.1f ms of %.0f ms wall\n",
        r_ms, (double)max_gap / 1e6, pct_us(99) / 1000.0, (unsigned long long)tick_n, (double)lat_max / 1e6, cpu_ms, (double)wall / 1e6);
    /* no polling anywhere: both threads sleep in the kernel, so the whole process burns almost no CPU */
    assert(cpu_ms < (double)wall / 1e6 * 0.35);
    *max_gap_out = max_gap; *latency_out = lat_max;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    loop = wl_event_loop_create();
    assert(loop);
    rw = ps5_render_wait_create(fake_wait, NULL, 2000ull * MS, NULL);
    assert(rw);
    tick_src = wl_event_loop_add_timer(loop, tick, NULL);
    frame_src = wl_event_loop_add_timer(loop, frame_timer, NULL);
    struct wl_event_source *fd_src = wl_event_loop_add_fd(loop, ps5_render_wait_fd(rw), WL_EVENT_READABLE, render_ready, NULL);
    assert(tick_src && frame_src && fd_src);

#ifdef RW_MUTANT_INLINE_WAIT
    puts("MUTANT: the dispatch thread waits for the render itself (the old behaviour)");
#else
    puts("render wait on a worker thread (render_wait.c):");
#endif
    const unsigned cases[] = { 2, 8, 20, 40 };
    for (unsigned i = 0; i < 4; i++) {
        uint64_t gap, lat;
        run_case(cases[i], &gap, &lat);
        /* the dispatch loop keeps serving a 4 ms timer while the GPU works: the gap is the timer period plus scheduler slack,
         * not the render time */
        if (!getenv("RW_REPORT_ONLY")) {            /* RW_REPORT_ONLY=1: print the table without judging it (the "before" numbers) */
            assert(gap < 16 * MS);
            assert(lat < (uint64_t)cases[i] * MS + 25 * MS);
        }
    }

    /* a failed wait is reported (ok = 0) and still arrives; post() reports a frame that needed no wait; a second submit is
     * refused only while the previous job has not been picked up */
    {
        struct ps5_render_done d;
        gpu_deadline[999] = now_ns();
        assert(ps5_render_wait_submit(rw, 77, 999));
        while (!ps5_render_wait_take(rw, &d)) usleep(1000);
        assert(d.commit_seq == 77 && d.ok == 0);
        assert(ps5_render_wait_post(rw, 78));
        assert(ps5_render_wait_take(rw, &d) && d.commit_seq == 78 && d.ok == 1);
        assert(!ps5_render_wait_take(rw, &d));
        puts("failed wait -> ok=0 result; post() -> ok=1 result; empty pipe -> nothing");
    }
    /* destroy while a wait is in progress joins after it, no leak */
    gpu_deadline[5] = now_ns() + 30 * MS;
    assert(ps5_render_wait_submit(rw, 5, 5));
    usleep(5000);
    wl_event_source_remove(fd_src);
    const uint64_t t = now_ns();
    ps5_render_wait_destroy(rw);
    assert(now_ns() - t >= 15 * MS);
    wl_event_source_remove(tick_src); wl_event_source_remove(frame_src);
    wl_event_loop_destroy(loop);
    puts("RENDER_WAIT_HOST PASS");
    return 0;
}
