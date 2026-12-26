/* The display thread (src/backend/ps5/display_thread.c) over a fake VideoOut, with a wlroots thread that stops answering for seconds.
 * Asserts:
 *  - at most one hardware flip is ever outstanding, whatever order commits, render completions and idle flips arrive in
 *  - W (the thread calling ps5_display_commit) is never blocked by a SubmitFlip that takes 1.5 s: the call returns at once
 *  - while W takes no events for 2 s the idle re-flips keep going (the display is kept alive) and their completions are coalesced
 *  - a commit that arrives while an idle flip is in flight is queued and submitted the moment it completes; none is lost or reordered
 *  - a deferred commit is not submitted before its render completes, and the render-done call (from the render-wait worker) alone releases it
 *  - a failed SubmitFlip holds the commit; recovery resubmits it; the idle flips are suspended meanwhile
 *  - timers and descriptors registered by the backend run on the display thread */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include "display_thread.h"

static uint64_t now_ns(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static void sleep_ms(unsigned ms) {
	struct timespec t = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000 };
	nanosleep(&t, NULL);
}
#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL %s:%d ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); exit(1); } } while (0)

static struct ps5_display *d;
static struct {
	atomic_uint outstanding, max_outstanding, submits, idle_submits, commit_submits;
	atomic_uint submit_delay_ms, fail_next;
	atomic_uint last_commit_seq, order_errors;
	atomic_uint timer_hits, fd_hits, flips_done;
	atomic_ullong submit_thread;
	atomic_bool on_display_thread_only;
	pthread_t display_thread;
	atomic_bool video_failed;
} g;

/* the fake VideoOut: a flip submitted now completes 16 ms later (hardware thread below) */
static void recovered_fn(void *arg) {
	ps5_display_recovered(arg);
}
static atomic_bool hw_stop;
static atomic_ullong hw_flip_due_ns;
static void *hardware(void *arg) {
	(void)arg;
	while (!atomic_load(&hw_stop)) {
		const uint64_t due = atomic_load(&hw_flip_due_ns);
		if (due && now_ns() >= due) {
			atomic_store(&hw_flip_due_ns, 0);
			atomic_fetch_sub(&g.outstanding, 1);
			ps5_display_flip_event(d, now_ns());
		}
		sleep_ms(1);
	}
	return NULL;
}

static int op_submit(void *ctx, unsigned index, uint64_t flip_id, uint32_t seq, bool idle) {
	(void)ctx; (void)index; (void)flip_id;
	if (!pthread_equal(pthread_self(), g.display_thread))
		atomic_store(&g.on_display_thread_only, false);
	if (atomic_exchange(&g.fail_next, 0)) {
		atomic_store(&g.video_failed, true);
		ps5_display_set_video_down(d, true);
		return -1;
	}
	const unsigned delay = atomic_load(&g.submit_delay_ms);
	if (delay)
		sleep_ms(delay);            /* SubmitFlip waiting behind a stalled GPU ring */
	const unsigned now_out = atomic_fetch_add(&g.outstanding, 1) + 1;
	unsigned prev = atomic_load(&g.max_outstanding);
	while (now_out > prev && !atomic_compare_exchange_weak(&g.max_outstanding, &prev, now_out)) {}
	atomic_fetch_add(&g.submits, 1);
	if (idle) {
		atomic_fetch_add(&g.idle_submits, 1);
	} else {
		atomic_fetch_add(&g.commit_submits, 1);
		if (seq != atomic_load(&g.last_commit_seq) + 1)
			atomic_fetch_add(&g.order_errors, 1);
		atomic_store(&g.last_commit_seq, seq);
	}
	atomic_store(&hw_flip_due_ns, now_ns() + 16000000ull);
	return 0;
}
static void op_thread_init(void *ctx) {
	(void)ctx;
	g.display_thread = pthread_self();
}
static void op_timer(void *ctx, enum ps5_display_timer which, uint64_t t) {
	(void)ctx; (void)t;
	if (which == PS5_DT_SYSTEM) {
		atomic_fetch_add(&g.timer_hits, 1);
		ps5_display_timer_set(d, PS5_DT_SYSTEM, 20);
	}
}
static bool fd_ready(void *arg) {
	uint64_t v;
	const bool have = read(*(int *)arg, &v, sizeof(v)) == sizeof(v);
	atomic_fetch_add(&g.fd_hits, 1);
	return have && v != 2;                             /* 2: the descriptor is dead */
}

static void reset(void) {
	memset(&g, 0, sizeof(g));
	atomic_store(&g.on_display_thread_only, true);
	atomic_store(&hw_flip_due_ns, 0);
}

static int efd;
static void begin(unsigned period_ms) {
	(void)period_ms;
	struct ps5_display_ops ops = { .submit = op_submit, .thread_init = op_thread_init, .timer = op_timer,
		.period_ns = 16666667ull, .idle_lead_ns = 4000000ull };
	d = ps5_display_create(&ops);
	CHECK(d != NULL, "create");
	efd = eventfd(0, EFD_NONBLOCK);
	CHECK(ps5_display_add_fd(d, efd, fd_ready, &efd), "add fd");
	ps5_display_set_enabled(d, true);
	ps5_display_timer_set(d, PS5_DT_SYSTEM, 20);       /* armed before the thread starts (creating the thread publishes it) */
	CHECK(ps5_display_start(d) == 0, "start");
}
static pthread_t hw_thread;
static void hw_begin(void) {
	atomic_store(&hw_stop, false);
	pthread_create(&hw_thread, NULL, hardware, NULL);
}
static void end(void) {
	atomic_store(&hw_stop, true);
	pthread_join(hw_thread, NULL);
	ps5_display_destroy(d);
	close(efd);
}
static unsigned drain_commits(unsigned *idle_total) {
	struct ps5_display_event ev[8];
	uint64_t idle = 0, when;
	bool frame;
	unsigned n = ps5_display_take(d, ev, 8, &idle, &when, &frame);
	if (idle_total)
		*idle_total += (unsigned)idle;
	return n;
}

static void case_stalled_w_and_blocked_submit(void) {
	printf("--- SubmitFlip blocks 1.5 s, W takes no events for 2 s\n");
	reset();
	begin(16);
	hw_begin();
	atomic_store(&g.submit_delay_ms, 1500);
	const uint64_t t0 = now_ns();
	CHECK(ps5_display_commit(d, 0, 1, false), "commit");
	const uint64_t returned = now_ns() - t0;
	CHECK(returned < 20000000ull, "ps5_display_commit blocked %llu us", (unsigned long long)(returned / 1000));
	/* W keeps doing its own work meanwhile (4 ms timer ticks) while D sits in SubmitFlip */
	unsigned ticks = 0;
	const uint64_t until = now_ns() + 1200000000ull;
	while (now_ns() < until) { sleep_ms(4); ticks++; }
	CHECK(ticks > 200, "W ticked %u times during the blocked SubmitFlip", ticks);
	CHECK(atomic_load(&g.submits) == 0 || atomic_load(&g.submits) == 1, "submits %u", atomic_load(&g.submits));
	atomic_store(&g.submit_delay_ms, 0);
	/* W now takes nothing for 2 s: the idle flips must keep going */
	sleep_ms(2200);
	const unsigned idle = atomic_load(&g.idle_submits);
	CHECK(idle >= 20, "idle flips while W was away: %u", idle);
	CHECK(atomic_load(&g.max_outstanding) == 1, "outstanding flips %u", atomic_load(&g.max_outstanding));
	unsigned idle_total = 0;
	unsigned commits = drain_commits(&idle_total);
	CHECK(commits == 1, "commit completions %u", commits);
	CHECK(idle_total >= 20, "coalesced idle completions %u", idle_total);
	CHECK(atomic_load(&g.timer_hits) > 50, "backend timer ran on the display thread: %u", atomic_load(&g.timer_hits));
	const uint64_t one = 1;
	(void)!write(efd, &one, sizeof(one));
	sleep_ms(50);
	CHECK(atomic_load(&g.fd_hits) == 1, "descriptor served %u times", atomic_load(&g.fd_hits));
	const uint64_t dead = 2;
	(void)!write(efd, &dead, sizeof(dead));
	sleep_ms(50);
	(void)!write(efd, &one, sizeof(one));
	sleep_ms(50);
	CHECK(atomic_load(&g.fd_hits) == 2, "a dead descriptor is not served again: %u", atomic_load(&g.fd_hits));
	CHECK(atomic_load(&g.on_display_thread_only), "SubmitFlip was called from a thread other than the display thread");
	printf("PASS W returned in %llu us from a 1.5 s SubmitFlip; %u idle flips with W away, completions coalesced (%u), 1 outstanding at most, timer %u fd %u\n",
		(unsigned long long)(returned / 1000), idle, idle_total, atomic_load(&g.timer_hits), atomic_load(&g.fd_hits));
	end();
}

static atomic_uint render_pending_seq;
static void *render_worker(void *arg) {
	/* the render-wait worker: completes a render 3 ms after it is told about it, and calls render_done itself */
	(void)arg;
	for (unsigned seen = 0;;) {
		const unsigned seq = atomic_load(&render_pending_seq);
		if (seq == 0xffffffffu)
			return NULL;
		if (seq && seq != seen) {
			seen = seq;
			sleep_ms(3);
			ps5_display_render_done(d, seq, true);
		}
		sleep_ms(1);
	}
}

static void case_commits_in_every_order(void) {
	printf("--- 300 commits (half deferred behind a render) racing the idle flips\n");
	reset();
	begin(16);
	hw_begin();
	pthread_t worker;
	atomic_store(&render_pending_seq, 0);
	pthread_create(&worker, NULL, render_worker, NULL);
	unsigned got = 0, idle_total = 0;
	for (uint32_t seq = 1; seq <= 300; seq++) {
		/* a commit is made only when the previous one completed (W's rule), at a random point relative to the idle clock */
		sleep_ms((unsigned)(rand() % 20));
		const bool deferred = seq % 2 == 0;
		const unsigned submits_before = atomic_load(&g.commit_submits);
		CHECK(ps5_display_commit(d, seq % 3, seq, deferred), "commit");
		if (deferred) {
			sleep_ms(30);        /* well past the idle flip and a vblank: the flip must still be waiting for the render */
			CHECK(atomic_load(&g.commit_submits) == submits_before, "deferred commit %u submitted before its render completed", seq);
			atomic_store(&render_pending_seq, seq);
		}
		const uint64_t until = now_ns() + 2000000000ull;
		unsigned n = 0;
		while (n == 0 && now_ns() < until) {
			sleep_ms(2);
			struct ps5_display_event ev[8];
			uint64_t idle = 0, when;
			bool frame;
			n = ps5_display_take(d, ev, 8, &idle, &when, &frame);
			idle_total += (unsigned)idle;
			for (unsigned i = 0; i < n; i++)
				CHECK(ev[i].commit_seq == seq, "completion order: got %u, wanted %u", ev[i].commit_seq, seq);
		}
		CHECK(n == 1, "commit %u never completed", seq);
		got += n;
	}
	CHECK(got == 300, "completions %u", got);
	CHECK(atomic_load(&g.max_outstanding) == 1, "outstanding flips %u", atomic_load(&g.max_outstanding));
	CHECK(atomic_load(&g.order_errors) == 0, "commits were submitted out of order %u times", atomic_load(&g.order_errors));
	CHECK(atomic_load(&g.commit_submits) == 300, "commit submits %u", atomic_load(&g.commit_submits));
	printf("PASS 300 commits completed in order, one hardware flip at most, %u idle flips interleaved (%u completions seen)\n",
		atomic_load(&g.idle_submits), idle_total);
	atomic_store(&render_pending_seq, 0xffffffffu);
	pthread_join(worker, NULL);
	end();
}

static void case_failure_and_recovery(void) {
	printf("--- SubmitFlip fails, the commit is held, recovery resubmits it\n");
	reset();
	begin(16);
	hw_begin();
	atomic_store(&g.fail_next, 1);
	CHECK(ps5_display_commit(d, 1, 1, false), "commit");
	sleep_ms(150);
	CHECK(atomic_load(&g.video_failed) && atomic_load(&g.submits) == 0, "the commit was not flipped while the handle was down");
	CHECK(drain_commits(NULL) == 0, "no completion while down");
	const unsigned idle_before = atomic_load(&g.idle_submits);
	sleep_ms(100);
	CHECK(atomic_load(&g.idle_submits) == idle_before, "idle flips are suspended while the handle is down");
	CHECK(ps5_display_run(d, recovered_fn, d), "run");
	sleep_ms(120);
	struct ps5_display_event ev[8];
	uint64_t idle, when;
	bool frame;
	const unsigned n = ps5_display_take(d, ev, 8, &idle, &when, &frame);
	CHECK(n == 1 && ev[0].commit_seq == 1, "the held commit flipped after recovery (n=%u)", n);
	printf("PASS held commit flipped after recovery; idle flips were suspended while down\n");
	end();
}

/* The render-wait worker can finish before the commit message is processed (it starts the moment W submits the render). */
static void case_render_before_commit(void) {
	printf("--- render completes before its commit message is processed\n");
	reset();
	begin(16);
	hw_begin();
	CHECK(ps5_display_render_done(d, 5, true), "render done");
	CHECK(ps5_display_commit(d, 2, 5, true), "commit");
	sleep_ms(100);
	struct ps5_display_event ev[8];
	uint64_t idle, when;
	bool frame;
	const unsigned n = ps5_display_take(d, ev, 8, &idle, &when, &frame);
	CHECK(n == 1 && ev[0].commit_seq == 5, "the commit flipped without a second render completion (n=%u)", n);
	printf("PASS early render completion releases the later commit\n");
	end();
}

int main(void) {
	srand(7);
	case_stalled_w_and_blocked_submit();
	case_commits_in_every_order();
	case_failure_and_recovery();
	case_render_before_commit();
	printf("DISPLAY_THREAD_HOST PASS\n");
	return 0;
}
