/* The dmabuf ready relay (src/backend/ps5/dmabuf_ready.c) over a fake gpud whose answer can block (idle_lock held by a retire thread). Asserts:
 *  - the wlroots side's arm returns at once (< 5 ms) with 1 and a read end while gpud's answer takes 1.5 s, and the byte 1 arrives when it does
 *  - ready / refused / pending-then-ready / producer lost map onto byte 1 / EOF / byte 1 / EOF on the event fd, as wlroots reads them
 *  - a cancel while pending cancels gpud's watch exactly once and the relay carries on; every gpud watch is cancelled exactly once
 *  - 200 pending commits are multiplexed on the one relay thread; gpud is only ever called from it */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <stdbool.h>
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

static int fake_arm(int fd, void **watch, int *event_fd) {
	if (!relay_thread) relay_thread = pthread_self();
	if (!pthread_equal(pthread_self(), relay_thread)) atomic_store(&wrong_thread, true);
	char mode = 0;
	if (read(fd, &mode, 1) != 1) return -EBADF;
	*watch = NULL; *event_fd = -1;
	switch (mode) {
	case M_READY: return 0;
	case M_REFUSE: return -EINVAL;
	case M_SLOW: sleep_ms(1500); return 0;
	default: {
		int pair[2];
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return -errno;
		struct watch *w = &watches[atomic_fetch_add(&nwatch, 1)];
		atomic_store(&w->tx, pair[1]);
		*watch = w;
		*event_fd = pair[0];
		return 1;
	}
	}
}
static void fake_cancel(void *p) {
	struct watch *w = p;
	atomic_fetch_add(&w->cancels, 1);
	atomic_fetch_add(&cancels_total, 1);
	const int tx = atomic_exchange(&w->tx, -1);
	if (tx >= 0) close(tx);              /* gpud's cancel closes its end */
}
/* the producer's side of a pending watch: a byte, or loss (close without one) */
static void producer(struct watch *w, bool ready) {
	const int tx = atomic_load(&w->tx);
	if (tx < 0) return;
	if (ready) { const char one = 1; assert(write(tx, &one, 1) == 1); }
	else { const int t = atomic_exchange(&w->tx, -1); if (t >= 0) close(t); }
}

/* wlroots' hook, as it calls it: the fd is a dmabuf fd; here a pipe whose one byte tells the fake gpud what to answer */
static int arm(char mode, void **token, int *event_fd) {
	int p[2];
	assert(pipe(p) == 0);
	assert(write(p[1], &mode, 1) == 1);
	const int rc = ps5_dmabuf_ready_arm(p[0], token, event_fd);
	close(p[0]); close(p[1]);               /* the relay holds its own dup */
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

int main(void) {
	const struct ps5_dmabuf_ready_ops ops = { .arm = fake_arm, .cancel = fake_cancel };
	struct ps5_dmabuf_ready *r = ps5_dmabuf_ready_create(&ops);
	assert(r);
	ps5_dmabuf_ready_set_default(r);
	void *token;
	int fd;

	/* gpud's answer blocks 1.5 s: the arm returns at once, the byte comes when gpud answers */
	uint64_t t0 = now_ns();
	assert(arm(M_SLOW, &token, &fd) == 1);
	const uint64_t arm_us = (now_ns() - t0) / 1000;
	assert(arm_us < 5000 && fd >= 0);
	unsigned ticks = 0;
	const uint64_t until = now_ns() + 1000000000ull;
	while (now_ns() < until) { sleep_ms(4); ticks++; }          /* the caller's own work meanwhile */
	assert(wait_event(fd, 0) == -1);                            /* not yet: gpud is still answering */
	assert(wait_event(fd, 1500) == 1);
	ps5_dmabuf_ready_cancel(token);
	close(fd);
	printf("PASS arm returned in %llu us while gpud's answer took 1.5 s (%u caller ticks); the byte 1 arrived when it did\n", (unsigned long long)arm_us, ticks);

	/* ready, refused */
	assert(arm(M_READY, &token, &fd) == 1 && wait_event(fd, 500) == 1);
	ps5_dmabuf_ready_cancel(token); close(fd);
	assert(arm(M_REFUSE, &token, &fd) == 1 && wait_event(fd, 500) == 0);       /* EOF: wlroots reports a lost producer */
	ps5_dmabuf_ready_cancel(token); close(fd);

	/* pending, then ready; pending, then the producer is lost */
	assert(arm(M_PENDING, &token, &fd) == 1);
	assert(wait_event(fd, 100) == -1);
	struct watch *w = &watches[nwatch - 1];
	producer(w, true);
	assert(wait_event(fd, 500) == 1);
	ps5_dmabuf_ready_cancel(token); close(fd);
	assert(arm(M_PENDING, &token, &fd) == 1);
	sleep_ms(50);
	producer(&watches[nwatch - 1], false);
	assert(wait_event(fd, 500) == 0);
	ps5_dmabuf_ready_cancel(token); close(fd);
	sleep_ms(50);
	for (unsigned i = 0; i < nwatch; i++) assert(atomic_load(&watches[i].cancels) == 1);
	printf("PASS ready / refused / pending-then-ready / producer lost -> byte 1 / EOF / byte 1 / EOF; every watch cancelled exactly once\n");

	/* a cancel while pending */
	const int before = atomic_load(&cancels_total);
	assert(arm(M_PENDING, &token, &fd) == 1);
	sleep_ms(50);
	ps5_dmabuf_ready_cancel(token);               /* the surface went away */
	close(fd);
	sleep_ms(100);
	assert(atomic_load(&cancels_total) == before + 1);
	assert(atomic_load(&watches[nwatch - 1].cancels) == 1);
	/* and the relay still serves */
	assert(arm(M_READY, &token, &fd) == 1 && wait_event(fd, 500) == 1);
	ps5_dmabuf_ready_cancel(token); close(fd);
	printf("PASS a cancel while pending cancels gpud's watch once; the relay carries on\n");

	/* 200 pending, multiplexed */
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
	printf("PASS 200 pending commits multiplexed on one relay thread, gpud only ever called from it\n");
	ps5_dmabuf_ready_destroy(r);
	printf("DMABUF_READY_HOST PASS\n");
	return 0;
}
