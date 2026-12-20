/* The per-thread heartbeat registry (src/thread_hb.c). Asserts:
 *  - a thread stuck in a named phase for longer than its threshold is reported once (BEGIN, with its name and phase), and again as RECOVERED with the
 *    stall's length when it leaves the phase
 *  - an idle thread (blocked on purpose) is never reported, however long, and is not stalled the moment it is busy again
 *  - a thread that beats is never reported
 *  - the window line carries each thread's largest beat gap and its stall count, and is empty when nothing happened */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "thread_hb.h"

static uint64_t now_ms(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}
static void sleep_ms(unsigned ms) {
	struct timespec t = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000 };
	nanosleep(&t, NULL);
}

static atomic_bool stop, release_stuck;
static struct ps5_hb *stuck, *idler, *beater;

static void *stuck_thread(void *arg) {
	(void)arg;
	ps5_hb_enter(stuck, "SubmitFlip");            /* a blocked SDK call */
	while (!atomic_load(&release_stuck)) sleep_ms(5);
	ps5_hb_leave(stuck);
	return NULL;
}
static void *idle_thread(void *arg) {
	(void)arg;
	ps5_hb_idle(idler);                           /* waiting for work */
	while (!atomic_load(&stop)) sleep_ms(5);
	return NULL;
}
static void *beat_thread(void *arg) {
	(void)arg;
	while (!atomic_load(&stop)) { ps5_hb_beat(beater); sleep_ms(50); }
	return NULL;
}

int main(void) {
	stuck = ps5_hb_register("display", 1000);
	idler = ps5_hb_register("import", 1000);
	beater = ps5_hb_register("input", 1000);
	assert(stuck && idler && beater);
	pthread_t a, b, c;
	pthread_create(&a, NULL, stuck_thread, NULL);
	pthread_create(&b, NULL, idle_thread, NULL);
	pthread_create(&c, NULL, beat_thread, NULL);

	struct ps5_hb_report r[8];
	unsigned begins = 0, reported_idle = 0, reported_beater = 0;
	uint64_t began_at = 0;
	const uint64_t t0 = now_ms();
	while (now_ms() - t0 < 1800) {
		sleep_ms(100);
		const unsigned n = ps5_hb_scan(now_ms(), r, 8);
		for (unsigned i = 0; i < n; i++) {
			if (!strcmp(r[i].name, "display") && r[i].event == PS5_HB_STALL_BEGIN) {
				begins++;
				began_at = now_ms() - t0;
				assert(!strcmp(r[i].phase, "SubmitFlip") && r[i].ms >= 1000 && r[i].ms < 1300);
			} else if (!strcmp(r[i].name, "import")) reported_idle++;
			else if (!strcmp(r[i].name, "input")) reported_beater++;
		}
	}
	assert(begins == 1 && reported_idle == 0 && reported_beater == 0);
	printf("PASS the thread stuck in SubmitFlip was reported once after %llu ms (threshold 1000); the idle and the beating thread never\n", (unsigned long long)began_at);

	char line[256];
	const size_t len = ps5_hb_format(line, sizeof(line), now_ms());
	assert(len > 0 && strstr(line, "display=") && strstr(line, "/1"));
	printf("PASS window line: %s\n", line);
	assert(ps5_hb_format(line, sizeof(line), now_ms()) == 0 || strstr(line, "display=0/0"));   /* the next window starts clean */

	atomic_store(&release_stuck, true);
	sleep_ms(150);
	unsigned recovered = 0;
	const unsigned n = ps5_hb_scan(now_ms(), r, 8);
	for (unsigned i = 0; i < n; i++)
		if (!strcmp(r[i].name, "display") && r[i].event == PS5_HB_STALL_RECOVERED) { recovered++; assert(r[i].ms >= 1000); }
	assert(recovered == 1);
	printf("PASS the stall's end is reported with its length\n");

	/* idle -> busy is not a stall */
	ps5_hb_busy(idler);
	sleep_ms(300);
	assert(ps5_hb_scan(now_ms(), r, 8) == 0);
	atomic_store(&stop, true);
	pthread_join(a, NULL); pthread_join(b, NULL); pthread_join(c, NULL);
	printf("THREAD_HB_HOST PASS\n");
	return 0;
}
