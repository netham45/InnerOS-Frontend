/* ps5log_ring_head and ps5log_stderr_counts: the lock-free progress counters of the frontend beacon. The head keeps counting past a ring lap and for
 * every producer (ps5log and ps5log_pf); the stderr drain's byte and line totals are read without its lock. */
#define _POSIX_C_SOURCE 200809L
#include "ps5log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stdout, "FAIL %s (line %d)\n", #cond, __LINE__); failures++; } } while (0)

int main(void) {
	if (freopen("counters.log", "w", stderr) == NULL) return 2;
	const uint64_t start = ps5log_ring_head();
	for (int i = 0; i < 10; i++) ps5log("line %d", i);
	CHECK(ps5log_ring_head() == start + 10);
	ps5log("two\nlines");                                   /* one call, two physical lines */
	CHECK(ps5log_ring_head() == start + 12);
	for (int i = 0; i < 3000; i++) ps5log("lap %d", i);        /* the ring holds 1024: the head is a production count, not a position */
	CHECK(ps5log_ring_head() == start + 3012);
	(void)ps5log_pf("pf one");                                /* no PC subscriber: refused, so not counted */
	const uint64_t after_pf = ps5log_ring_head();
	CHECK(after_pf == start + 3012 || after_pf == start + 3013);

	char was[64];
	CHECK(ps5log_drain_stderr(was, sizeof(was)) == 0);
	uint64_t bytes0 = 0, lines0 = 0;
	ps5log_stderr_counts(&bytes0, &lines0);
	CHECK(bytes0 == 0 && lines0 == 0);
	const char text[] = "hello from mesa\nsecond line\n";
	CHECK(write(STDERR_FILENO, text, sizeof(text) - 1) == (ssize_t)(sizeof(text) - 1));
	uint64_t bytes = 0, lines = 0;
	for (int i = 0; i < 200 && lines < 2; i++) {
		struct timespec pause = { .tv_nsec = 10000000 };
		nanosleep(&pause, NULL);
		ps5log_stderr_counts(&bytes, &lines);
	}
	/* the host ps5log mirrors its own forwarding of those lines to stderr too (the drain skips them): at least what was written */
	CHECK(bytes >= sizeof(text) - 1 && lines >= 2);
	ps5log_stderr_counts(NULL, &lines);                       /* either pointer may be absent */
	ps5log_stderr_counts(&bytes, NULL);
	remove("counters.log");
	if (failures) return 1;
	puts("ps5log counters: ok");
	return 0;
}
