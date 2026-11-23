/* The reason the layer exists: while the libc allocator is unavailable (its lock
 * held across a kernel wait, as jemalloc's was in the R24 console run), threads
 * that allocate within the layer's limits must not notice.
 *
 * ps5wl_alloc.c is compiled here with -D__real_malloc=stalled_malloc ... so its
 * libc fallbacks hit the gate below instead of glibc. A holder thread owns the
 * gate for 1.5 s. Meanwhile N workers run a mixed-size, cross-thread malloc/free
 * workload; the test asserts the libc gate was never entered by them (a count,
 * not a timing), that no operation took anywhere near the stall, and that a
 * request over the served limit - the one thing that must reach libc - really
 * waited for the holder (so the stall was effective).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ps5wl_alloc.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern void *__real_malloc(size_t);
extern void *__real_calloc(size_t, size_t);
extern void *__real_realloc(void *, size_t);
extern void __real_free(void *);
extern void *__real_memalign(size_t, size_t);
extern int __real_posix_memalign(void **, size_t, size_t);
extern void *__real_aligned_alloc(size_t, size_t);
extern size_t __real_malloc_usable_size(void *);

static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static atomic_ulong gate_entries;
static inline void enter(void) {
	atomic_fetch_add(&gate_entries, 1);
	pthread_mutex_lock(&gate);
}
static inline void leave(void) { pthread_mutex_unlock(&gate); }

void *stalled_malloc(size_t n) { enter(); void *p = __real_malloc(n); leave(); return p; }
void *stalled_calloc(size_t c, size_t n) { enter(); void *p = __real_calloc(c, n); leave(); return p; }
void *stalled_realloc(void *q, size_t n) { enter(); void *p = __real_realloc(q, n); leave(); return p; }
void stalled_free(void *q) { enter(); __real_free(q); leave(); }
void *stalled_memalign(size_t a, size_t n) { enter(); void *p = __real_memalign(a, n); leave(); return p; }
int stalled_posix_memalign(void **o, size_t a, size_t n) { enter(); int r = __real_posix_memalign(o, a, n); leave(); return r; }
void *stalled_aligned_alloc(size_t a, size_t n) { enter(); void *p = __real_aligned_alloc(a, n); leave(); return p; }
size_t stalled_malloc_usable_size(void *q) { enter(); size_t r = __real_malloc_usable_size(q); leave(); return r; }

static int failures;
#define CHECK(cond) do { if (!(cond)) { \
	fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static uint64_t now_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}
static void sleep_ms(long ms) {
	struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
	nanosleep(&ts, NULL);
}

#define WORKERS 8
#define SLOTS 512
static atomic_uintptr_t slots[SLOTS];
static atomic_bool stop;
static atomic_int ready_workers;
static atomic_bool go;
static atomic_ulong ops;
static atomic_ulong corrupt;
static uint64_t worst[WORKERS];

static void *holder(void *arg) {
	(void)arg;
	pthread_mutex_lock(&gate);   /* the "allocator lock held across a kernel wait" */
	sleep_ms(1500);
	pthread_mutex_unlock(&gate);
	return NULL;
}

static void *worker(void *arg) {
	unsigned id = (unsigned)(uintptr_t)arg;
	uint64_t s = 0x9e3779b97f4a7c15ull * (id + 1);
	/* warm-up: this thread's mimalloc heap exists before the measured window */
	void *w = ps5wl_malloc(64);
	ps5wl_free(w);
	atomic_fetch_add(&ready_workers, 1);
	while (!atomic_load(&go)) sleep_ms(1);
	uint64_t worst_ns = 0;
	while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
		s ^= s << 13; s ^= s >> 7; s ^= s << 17;
		size_t n = 24 + s % ((s & 0xf) == 0 ? 600000 : 3000);
		uint64_t t0 = now_ns();
		unsigned char *p = ps5wl_malloc(n);
		if (p) { memset(p, (int)id, n < 64 ? n : 64); p[n - 1] = (unsigned char)id; }
		unsigned char *old = (unsigned char *)atomic_exchange(&slots[(s >> 20) % SLOTS], (uintptr_t)p);
		if (old) ps5wl_free(old);
		uint64_t d = now_ns() - t0;
		if (d > worst_ns) worst_ns = d;
		if (!p) atomic_fetch_add(&corrupt, 1);
		atomic_fetch_add_explicit(&ops, 1, memory_order_relaxed);
	}
	worst[id] = worst_ns;
	return NULL;
}

static uint64_t control_elapsed;
static void *control(void *arg) {
	(void)arg;
	uint64_t t0 = now_ns();
	void *big = ps5wl_malloc((size_t)9 << 20);   /* over the served limit: needs libc */
	control_elapsed = now_ns() - t0;
	CHECK(big != NULL && !ps5wl_alloc_owns(big));
	ps5wl_free(big);
	return NULL;
}

int main(void) {
	void *warm = ps5wl_malloc(1);   /* initialise the layer before the stall */
	pthread_t h, c, w[WORKERS];
	pthread_create(&h, NULL, holder, NULL);
	sleep_ms(100);                   /* holder owns the gate */
	for (unsigned i = 0; i < WORKERS; i++) pthread_create(&w[i], NULL, worker, (void *)(uintptr_t)i);
	while (atomic_load(&ready_workers) < WORKERS) sleep_ms(1);
	unsigned long entries_before = atomic_load(&gate_entries);
	atomic_store(&go, true);
	sleep_ms(200);
	pthread_create(&c, NULL, control, NULL);   /* blocked on the gate for the rest of the stall */
	sleep_ms(800);
	atomic_store(&stop, true);
	for (unsigned i = 0; i < WORKERS; i++) pthread_join(w[i], NULL);
	unsigned long entries_during = atomic_load(&gate_entries) - entries_before;
	pthread_join(h, NULL);
	pthread_join(c, NULL);

	uint64_t worst_all = 0;
	for (unsigned i = 0; i < WORKERS; i++) if (worst[i] > worst_all) worst_all = worst[i];
	/* entries_during counts the control thread's single 9 MiB request */
	printf("stall: holder owned the libc gate 1500 ms; workers did %lu ops, worst op %.3f ms, "
	       "libc gate entries during window=%lu (control's 9 MiB request waited %.0f ms)\n",
	       atomic_load(&ops), (double)worst_all / 1e6, entries_during, (double)control_elapsed / 1e6);
	CHECK(atomic_load(&ops) > 100000);
	CHECK(atomic_load(&corrupt) == 0);
	CHECK(entries_during == 1);          /* only the control's over-limit request reached libc */
	CHECK(worst_all < 250u * 1000000u);  /* far below the 1.5 s stall (host scheduling noise allowed) */
	CHECK(control_elapsed > 700u * 1000000u);   /* the stall was real: libc-bound requests waited */
	for (unsigned i = 0; i < SLOTS; i++) {
		void *p = (void *)atomic_load(&slots[i]);
		if (p) ps5wl_free(p);
	}
	ps5wl_free(warm);
	struct ps5wl_alloc_stats st;
	ps5wl_alloc_get_stats(&st);
	CHECK(st.misrouted == 0 && st.fallback_exhausted == 0);
	if (failures) return 1;
	puts("ps5wl-alloc-stall: PASS");
	return 0;
}
