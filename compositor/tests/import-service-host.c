/* The import service (src/backend/ps5/import_service.c): blocking import work (gpud's scanout lock, the kernel's direct-memory map) runs on its
 * own thread. Asserts:
 *  - submit returns at once while the work blocks for 1.5 s, and the submitting thread keeps running its own 4 ms ticker (>= 250 ticks meanwhile)
 *  - the work runs on the service thread, the completion on the thread that dispatches (the submitter's), in submission order, exactly once
 *  - a full ring refuses (the caller falls back to inline work); stop runs everything queued; a submit after stop is refused; completions of
 *    stopped work are still delivered by dispatch */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "import_service.h"

static uint64_t now_ns(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static void sleep_ms(unsigned ms) {
	struct timespec t = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000 };
	nanosleep(&t, NULL);
}

static pthread_t main_thread, service_thread;
struct job { unsigned id, sleep_ms; atomic_uint works, dones; };
static atomic_uint next_work, next_done, order_errors, wrong_thread;

static void work(void *p) {
	struct job *j = p;
	if (service_thread == 0) service_thread = pthread_self();
	if (!pthread_equal(pthread_self(), service_thread) || pthread_equal(pthread_self(), main_thread)) atomic_fetch_add(&wrong_thread, 1);
	if (j->sleep_ms) sleep_ms(j->sleep_ms);
	if (atomic_fetch_add(&next_work, 1) != j->id) atomic_fetch_add(&order_errors, 1);
	atomic_fetch_add(&j->works, 1);
}
static void done(void *p) {
	struct job *j = p;
	if (!pthread_equal(pthread_self(), main_thread)) atomic_fetch_add(&wrong_thread, 1);
	if (atomic_fetch_add(&next_done, 1) != j->id) atomic_fetch_add(&order_errors, 1);
	atomic_fetch_add(&j->dones, 1);
}

int main(void) {
	main_thread = pthread_self();
	struct ps5_import_svc *svc = ps5_import_svc_create(NULL);
	assert(svc);

	/* a blocked import does not stall the submitter */
	static struct job slow = { .id = 0, .sleep_ms = 1500 };
	const uint64_t t0 = now_ns();
	assert(ps5_import_svc_submit(svc, work, done, &slow));
	const uint64_t submit_us = (now_ns() - t0) / 1000;
	assert(submit_us < 5000);
	unsigned ticks = 0, delivered = 0;
	const uint64_t until = now_ns() + 1800000000ull;
	struct pollfd pfd = { .fd = ps5_import_svc_event_fd(svc), .events = POLLIN };
	while (now_ns() < until) {
		sleep_ms(4);
		ticks++;
		if (poll(&pfd, 1, 0) > 0) delivered += ps5_import_svc_dispatch(svc);
	}
	assert(ticks >= 250 && delivered == 1 && slow.dones == 1 && slow.works == 1);
	printf("PASS submit returned in %llu us; the submitter ticked %u times during a 1.5 s import; completion delivered on its own thread\n",
		(unsigned long long)submit_us, ticks);

	/* order, threads, exactly once; a full ring refuses */
	static struct job jobs[400];
	unsigned submitted = 0, refused = 0;
	for (unsigned i = 0; i < 400; i++) {
		jobs[i].id = 1 + i;
		if (ps5_import_svc_submit(svc, work, done, &jobs[i])) submitted++;
		else { refused++; break; }
	}
	assert(submitted == 128 && refused == 1);      /* in + out together stay within the 128-entry ring */
	assert(ps5_import_svc_outstanding(svc) == 128);
	ps5_import_svc_stop(svc);
	assert(!ps5_import_svc_submit(svc, work, done, &jobs[300]));
	unsigned n = 0;
	while (ps5_import_svc_outstanding(svc)) n += ps5_import_svc_dispatch(svc);
	assert(n == 128);
	for (unsigned i = 0; i < 128; i++) assert(jobs[i].works == 1 && jobs[i].dones == 1);
	assert(atomic_load(&order_errors) == 0 && atomic_load(&wrong_thread) == 0);
	printf("PASS %u jobs ran in order on the service thread and completed once each on the submitter; a full ring and a stopped service refuse\n", n);
	ps5_import_svc_destroy(svc);
	printf("IMPORT_SERVICE_HOST PASS\n");
	return 0;
}
