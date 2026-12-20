/* The dmabuf ready relay (src/backend/ps5/dmabuf_ready.c) over a fake gpud whose answers can block (idle_lock held by a retire thread). Asserts:
 *  - an already idle resource is answered inline (0) by the non-blocking query: no thread, no fd, no token; a refusal likewise
 *  - the wlroots side's arm returns at once (< 5 ms) while gpud's lock is busy / its answer takes 1.5 s, and the byte 1 arrives when gpud answers
 *  - without the inline query the relay maps ready / refused / pending-then-ready / producer lost onto byte 1 / EOF / byte 1 / EOF as wlroots reads them
 *  - a cancel while pending cancels gpud's watch exactly once and the relay carries on; every gpud watch is cancelled exactly once
 *  - 200 pending commits are multiplexed on one relay thread; the blocking gpud call is only ever made from it
 * and measures the latency one dmabuf commit adds, with and without the inline fast path. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "dmabuf_ready.h"

static uint64_t now_ns(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static void sleep_ms(unsigned ms) {
	struct timespec t = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000 };
	nanosleep(&t, NULL);
}

enum { M_READY = 'r', M_REFUSE = 'x', M_SLOW = 's', M_PENDING = 'p' };
struct watch { atomic_int tx; atomic_int cancels; };
#define MAX_WATCH 512
static struct watch watches[MAX_WATCH];
static atomic_uint nwatch;
static atomic_int cancels_total;
static pthread_t relay_thread;
static atomic_bool wrong_thread;

static char mode_of(int fd) {
	char mode = 0;
	if (pread(fd, &mode, 1, 0) != 1) return 0;     /* the fd is a file whose first byte says what gpud answers */
	return mode;
}
static int fake_arm(int fd, void **watch, int *event_fd) {
	if (!relay_thread) relay_thread = pthread_self();
	if (!pthread_equal(pthread_self(), relay_thread)) atomic_store(&wrong_thread, true);
	const char mode = mode_of(fd);
	*watch = NULL; *event_fd = -1;
	switch (mode) {
	case M_READY: return 0;
	case M_REFUSE: return -EINVAL;
	case M_SLOW: sleep_ms(1500); return 0;
	case M_PENDING: {
		int pair[2];
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return -errno;
		struct watch *w = &watches[atomic_fetch_add(&nwatch, 1)];
		atomic_store(&w->tx, pair[1]);
		*watch = w;
		*event_fd = pair[0];
		return 1;
	}
	default: return -EBADF;
	}
}
static void fake_cancel(void *p) {
	struct watch *w = p;
	atomic_fetch_add(&w->cancels, 1);
	atomic_fetch_add(&cancels_total, 1);
	const int tx = atomic_exchange(&w->tx, -1);
	if (tx >= 0) close(tx);              /* gpud's cancel closes its end */
}
/* ps5wl_gpud_resource_ready_try_v1: the lock is "busy" for the slow mode */
static int fake_try(int fd) {
	switch (mode_of(fd)) {
	case M_READY: return 0;
	case M_REFUSE: return -EINVAL;
	case M_SLOW: return -EAGAIN;
	default: return 1;
	}
}
/* the producer's side of a pending watch: a byte, or loss (close without one) */
static void producer(struct watch *w, bool ready) {
	const int tx = atomic_load(&w->tx);
	if (tx < 0) return;
	if (ready) { const char one = 1; assert(write(tx, &one, 1) == 1); }
	else { const int t = atomic_exchange(&w->tx, -1); if (t >= 0) close(t); }
}

/* wlroots' hook, as it calls it: the fd is a dmabuf fd; here an unlinked file whose first byte tells the fake gpud what to answer */
static int arm(char mode, void **token, int *event_fd) {
	char path[] = "/tmp/dmabuf-ready-XXXXXX";
	const int f = mkstemp(path);
	assert(f >= 0);
	unlink(path);
	assert(write(f, &mode, 1) == 1);
	const int rc = ps5_dmabuf_ready_arm(f, token, event_fd);
	close(f);                               /* the relay holds its own dup */
	return rc;
}
/* what host_memory_wait_ready reads: 1 = byte 1, 0 = EOF or another byte (producer lost), -1 = nothing within timeout */
static int wait_event(int fd, int timeout_ms) {
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	if (poll(&pfd, 1, timeout_ms) <= 0) return -1;
	char b;
	const ssize_t n = read(fd, &b, 1);
	return n == 1 && b == 1 ? 1 : 0;
}
static int cmp(const void *a, const void *b) {
	const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}

int main(void) {
	void *token;
	int fd;

	/* ---- with the inline query (the production configuration) ---- */
	const struct ps5_dmabuf_ready_ops fast_ops = { .arm = fake_arm, .cancel = fake_cancel, .try_ready = fake_try };
	struct ps5_dmabuf_ready *r = ps5_dmabuf_ready_create(&fast_ops);
	assert(r);
	ps5_dmabuf_ready_set_default(r);

	assert(arm(M_READY, &token, &fd) == 0 && token == NULL && fd == -1);        /* idle: answered inline, nothing allocated */
	assert(arm(M_REFUSE, &token, &fd) == -EINVAL && token == NULL && fd == -1);
	assert(!relay_thread);                                                       /* gpud's blocking call was never made */
	printf("PASS an idle resource is answered inline (no relay, no fd); a refusal likewise; gpud's blocking call not made\n");

	uint64_t t0 = now_ns();
	assert(arm(M_SLOW, &token, &fd) == 1);                                       /* the lock is busy: the relay answers */
	const uint64_t arm_us = (now_ns() - t0) / 1000;
	assert(arm_us < 5000 && fd >= 0);
	unsigned ticks = 0;
	const uint64_t until = now_ns() + 1000000000ull;
	while (now_ns() < until) { sleep_ms(4); ticks++; }                           /* the caller's own work meanwhile */
	assert(wait_event(fd, 0) == -1);                                             /* not yet: gpud is still answering */
	assert(wait_event(fd, 1500) == 1);
	ps5_dmabuf_ready_cancel(token);
	close(fd);
	printf("PASS lock busy / answer takes 1.5 s: arm returned in %llu us (%u caller ticks), the byte 1 arrived when gpud answered\n",
		(unsigned long long)arm_us, ticks);

	assert(arm(M_PENDING, &token, &fd) == 1);                                    /* a producer pending: the relay makes the watch */
	assert(wait_event(fd, 100) == -1);
	producer(&watches[nwatch - 1], true);
	assert(wait_event(fd, 500) == 1);
	ps5_dmabuf_ready_cancel(token); close(fd);
	ps5_dmabuf_ready_destroy(r);

	/* ---- the relay alone (no inline query) ---- */
	const struct ps5_dmabuf_ready_ops relay_ops = { .arm = fake_arm, .cancel = fake_cancel };
	r = ps5_dmabuf_ready_create(&relay_ops);
	assert(r);
	ps5_dmabuf_ready_set_default(r);
	unsigned base = nwatch;
	assert(arm(M_READY, &token, &fd) == 1 && wait_event(fd, 500) == 1);
	ps5_dmabuf_ready_cancel(token); close(fd);
	assert(arm(M_REFUSE, &token, &fd) == 1 && wait_event(fd, 500) == 0);        /* EOF: wlroots reports a lost producer */
	ps5_dmabuf_ready_cancel(token); close(fd);
	assert(arm(M_PENDING, &token, &fd) == 1);
	sleep_ms(50);                                    /* the relay makes gpud's watch asynchronously */
	producer(&watches[nwatch - 1], true);
	assert(wait_event(fd, 500) == 1);
	ps5_dmabuf_ready_cancel(token); close(fd);
	assert(arm(M_PENDING, &token, &fd) == 1);
	sleep_ms(50);
	producer(&watches[nwatch - 1], false);
	assert(wait_event(fd, 500) == 0);
	ps5_dmabuf_ready_cancel(token); close(fd);
	sleep_ms(50);
	for (unsigned i = base; i < nwatch; i++) assert(atomic_load(&watches[i].cancels) == 1);
	printf("PASS relay alone: ready / refused / pending-then-ready / producer lost -> byte 1 / EOF / byte 1 / EOF; every watch cancelled exactly once\n");

	const int before = atomic_load(&cancels_total);
	assert(arm(M_PENDING, &token, &fd) == 1);
	sleep_ms(50);
	ps5_dmabuf_ready_cancel(token);               /* the surface went away */
	close(fd);
	sleep_ms(100);
	assert(atomic_load(&cancels_total) == before + 1);
	assert(arm(M_READY, &token, &fd) == 1 && wait_event(fd, 500) == 1);          /* and the relay still serves */
	ps5_dmabuf_ready_cancel(token); close(fd);
	printf("PASS a cancel while pending cancels gpud's watch once; the relay carries on\n");

	void *tokens[200]; int fds[200];
	const unsigned first = nwatch;
	for (unsigned i = 0; i < 200; i++) assert(arm(M_PENDING, &tokens[i], &fds[i]) == 1);
	sleep_ms(100);
	assert(nwatch - first == 200);
	for (unsigned i = 0; i < 200; i++) producer(&watches[first + i], i % 5 != 0);
	unsigned got_ready = 0, got_lost = 0;             /* the relay arms its fresh jobs in any order: count outcomes, not positions */
	for (unsigned i = 0; i < 200; i++) { const int e = wait_event(fds[i], 1000); assert(e >= 0); if (e) got_ready++; else got_lost++; }
	assert(got_ready == 160 && got_lost == 40);
	for (unsigned i = 0; i < 200; i++) { ps5_dmabuf_ready_cancel(tokens[i]); close(fds[i]); }
	sleep_ms(100);
	for (unsigned i = first; i < nwatch; i++) assert(atomic_load(&watches[i].cancels) == 1);
	assert(!atomic_load(&wrong_thread));
	printf("PASS 200 pending commits multiplexed on one relay thread, the blocking gpud call only ever made from it\n");

	/* ---- what one commit of an idle resource costs: from the wlroots hook being called until that thread may proceed (the fd is prepared once) ---- */
	enum { N = 3000 };
	static uint64_t relay_ns[N], fast_ns[N];
	char path[] = "/tmp/dmabuf-ready-XXXXXX";
	const int idle_fd = mkstemp(path);
	assert(idle_fd >= 0);
	unlink(path);
	const char ready_mode = M_READY;
	assert(write(idle_fd, &ready_mode, 1) == 1);
	for (unsigned i = 0; i < N; i++) {            /* relay alone: the hook call + the relay's wake-up + gpud's answer + the byte */
		const uint64_t a = now_ns();
		assert(ps5_dmabuf_ready_arm(idle_fd, &token, &fd) == 1 && wait_event(fd, 1000) == 1);
		relay_ns[i] = now_ns() - a;
		ps5_dmabuf_ready_cancel(token); close(fd);
	}
	ps5_dmabuf_ready_destroy(r);
	r = ps5_dmabuf_ready_create(&fast_ops);
	ps5_dmabuf_ready_set_default(r);
	for (unsigned i = 0; i < N; i++) {            /* with the inline query: the hook call itself answers */
		const uint64_t a = now_ns();
		assert(ps5_dmabuf_ready_arm(idle_fd, &token, &fd) == 0);
		fast_ns[i] = now_ns() - a;
	}
	close(idle_fd);
	qsort(relay_ns, N, sizeof(relay_ns[0]), cmp);
	qsort(fast_ns, N, sizeof(fast_ns[0]), cmp);
	printf("MEASURED per-commit added latency, idle resource, %d commits:\n"
		"  relay only      : p50 %llu us  p99 %llu us  max %llu us\n"
		"  inline fast path: p50 %llu ns  p99 %llu ns  max %llu ns\n", N,
		(unsigned long long)(relay_ns[N / 2] / 1000), (unsigned long long)(relay_ns[N * 99 / 100] / 1000), (unsigned long long)(relay_ns[N - 1] / 1000),
		(unsigned long long)fast_ns[N / 2], (unsigned long long)fast_ns[N * 99 / 100], (unsigned long long)fast_ns[N - 1]);
	assert(fast_ns[N / 2] * 10 < relay_ns[N / 2]);
	ps5_dmabuf_ready_destroy(r);
	printf("DMABUF_READY_HOST PASS\n");
	return 0;
}
