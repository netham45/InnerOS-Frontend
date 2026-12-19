/* Host test of the small-object heap (common/bigheap/ps5wl_slab.c) and its place in the router (ps5wl_heap_route.c).  The heap is process-global, so every
 * scenario runs in a forked child.  The "SDK allocator" below is glibc behind one mutex: the shape of the console's libc heap.
 *   cc -std=gnu11 -O2 -Wall -Wextra -Werror -DPS5WL_SLAB_TEST -pthread -I common/bigheap -o slab common/bigheap/test/slab.c common/bigheap/ps5wl_slab.c \
 *      common/bigheap/ps5wl_bigheap.c common/bigheap/ps5wl_heap_route.c && ./slab   (-DPS5WL_SLAB_TEST exposes the registry and a probe hook to scenario registry-raw) */
#define _GNU_SOURCE
#include "ps5wl_bigheap.h"
#include "ps5wl_heap_route.h"
#include "ps5wl_slab.h"

#include <malloc.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t sdk_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_ullong sdk_calls, sdk_live_spans;
#define SDK(expr) ({ pthread_mutex_lock(&sdk_lock); atomic_fetch_add(&sdk_calls, 1); __typeof__(expr) r_ = (expr); pthread_mutex_unlock(&sdk_lock); r_; })
void *__real_malloc(size_t n) { return SDK(malloc(n)); }
void *__real_calloc(size_t c, size_t n) { return SDK(calloc(c, n)); }
void *__real_realloc(void *p, size_t n) { return SDK(realloc(p, n)); }
void __real_free(void *p) { pthread_mutex_lock(&sdk_lock); atomic_fetch_add(&sdk_calls, 1); free(p); pthread_mutex_unlock(&sdk_lock); }
int __real_posix_memalign(void **o, size_t a, size_t n) { return SDK(posix_memalign(o, a, n)); }
void *__real_aligned_alloc(size_t a, size_t n) { return SDK(aligned_alloc(a, n)); }
void *__real_memalign(size_t a, size_t n)
{
	void *p = SDK(memalign(a, n));
	if (p && a == PS5WL_SLAB_SPAN)
		atomic_fetch_add(&sdk_live_spans, 1);
	return p;
}
size_t __real_malloc_usable_size(void *p) { return SDK(malloc_usable_size(p)); }

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); _exit(1); } } while (0)
#define MIB ((size_t)1 << 20)

static uint64_t rng_next(uint64_t *s)
{
	*s ^= *s << 13;
	*s ^= *s >> 7;
	*s ^= *s << 17;
	return *s;
}

/* each block carries its own address and size in every 8-byte word of its first and last 32 bytes: an overlap or a clobber shows when it is freed */
static void stamp(void *p, size_t n, uint64_t tag)
{
	unsigned char *b = p;
	for (size_t i = 0; i < n && i < 32; i++) b[i] = (unsigned char)(tag + i);
	for (size_t i = n > 32 ? n - 32 : 0; i < n; i++) b[i] = (unsigned char)(tag + i);
}

static bool stamp_ok(const void *p, size_t n, uint64_t tag)
{
	const unsigned char *b = p;
	for (size_t i = 0; i < n && i < 32; i++) if (b[i] != (unsigned char)(tag + i)) return false;
	for (size_t i = n > 32 ? n - 32 : 0; i < n; i++) if (b[i] != (unsigned char)(tag + i)) return false;
	return true;
}

static void sc_basic(void)
{
	CHECK(!ps5wl_slab_alloc(64));   /* off until initialised */
	CHECK(!ps5wl_slab_init(0));
	CHECK(ps5wl_slab_init(64 * MIB));
	CHECK(ps5wl_slab_init(1 * MIB));   /* the first call wins */
	struct ps5wl_slab_stats st;
	ps5wl_slab_stats(&st);
	CHECK(st.max_bytes == 64 * MIB);
	CHECK(!ps5wl_slab_alloc(PS5WL_SLAB_MAX + 1));
	for (size_t n = 0; n <= PS5WL_SLAB_MAX; n++) {
		void *p = ps5wl_slab_alloc(n);
		CHECK(p);
		CHECK(((uintptr_t)p & (PS5WL_SLAB_ALIGN - 1)) == 0);
		const size_t u = ps5wl_slab_usable(p);
		CHECK(u >= n && u >= 1);
		CHECK(u - (n ? n : 1) <= (n > 128 ? n / 4 : 15));   /* classes are at most 25% apart */
		memset(p, 0xEE, u);                         /* the whole usable size is ours */
		CHECK(ps5wl_slab_free(p));
	}
	int stack_obj;
	void *sdk = malloc(64);
	CHECK(!ps5wl_slab_usable(&stack_obj) && !ps5wl_slab_free(&stack_obj));
	CHECK(!ps5wl_slab_usable(sdk) && !ps5wl_slab_free(sdk));
	CHECK(!ps5wl_slab_usable(NULL));
	free(sdk);
	/* the sizes of the classes themselves: a block of exactly a class size is that class, one byte more is the next */
	static const size_t edges[] = { 16, 32, 128, 160, 256, 320, 512, 640, 1024, 1280, 2048, 2560, 4096, 8192, 10240, 32768, 40960, 57344 };
	for (size_t i = 0; i < sizeof(edges) / sizeof(edges[0]); i++) {
		void *a = ps5wl_slab_alloc(edges[i]), *b = ps5wl_slab_alloc(edges[i] + 1);
		CHECK(a && ps5wl_slab_usable(a) == edges[i]);
		if (edges[i] < PS5WL_SLAB_MAX) CHECK(b && ps5wl_slab_usable(b) > edges[i]);
		ps5wl_slab_free(a);
		if (b) ps5wl_slab_free(b);
	}
	/* distinct blocks never overlap and recycle: allocate a span's worth twice */
	enum { N = 4000 };
	static void *blk[N];
	for (int round = 0; round < 2; round++) {
		for (int i = 0; i < N; i++) { blk[i] = ps5wl_slab_alloc(48); CHECK(blk[i]); stamp(blk[i], 48, (uint64_t)i); }
		for (int i = 0; i < N; i++) CHECK(stamp_ok(blk[i], 48, (uint64_t)i));
		for (int i = 0; i < N; i++) CHECK(ps5wl_slab_free(blk[i]));
	}
	ps5wl_slab_stats(&st);
	CHECK(st.alloc_n == st.free_n);
	CHECK(st.span_live - st.pool_spans <= 24 + 2 + 20 * 16);   /* emptied spans went back; at most the retained spare of each of the 24 small classes (the loop above) and the 48 byte class's, and of the 20 large ones (16 units each) */
	CHECK(st.span_released > 0);
}

/* The production cap (384 MiB = 24576 spans): the registry takes every span, none is refused, and the layer serves until the cap.  (The 64 MiB default was full
 * two minutes into a BL4 load and every later small block went back to the SDK allocator's one mutex.) */
/* The router counts what reaches the SDK allocator by size, with its time, and what the operator new path declined. */
static void sc_route_stats(void)
{
	CHECK(ps5wl_slab_init(16ull << 20));
	struct ps5wl_route_stats a, b;
	ps5wl_route_stats_get(&a);
	void *p[40];
	for (int i = 0; i < 10; i++) p[i] = ps5wl_malloc(100);          /* the slab */
	for (int i = 10; i < 20; i++) p[i] = ps5wl_malloc(4096);        /* a large slab class: not the SDK */
	for (int i = 20; i < 30; i++) p[i] = ps5wl_calloc(10, 6000);    /* 60000: the slab's top class (64 KiB), nothing between it and the large-block heap's threshold is the SDK's */
	for (int i = 30; i < 40; i++) p[i] = ps5wl_malloc(70000);       /* the large-block heap is off here: the SDK, bucket 4 */
	for (int i = 0; i < 40; i++) CHECK(p[i]);
	for (int i = 0; i < 40; i++) ps5wl_free(p[i]);
	CHECK(ps5wl_cxx_new(60000) && !ps5wl_cxx_new(70000) && ps5wl_cxx_new(5000) && ps5wl_cxx_new(64));
	ps5wl_route_stats_get(&b);
	CHECK(b.calls[0] == a.calls[0] && b.calls[1] == a.calls[1] && b.calls[2] == a.calls[2]);
	CHECK(b.calls[3] == a.calls[3] && b.calls[4] - a.calls[4] == 10);
	CHECK(b.calls[5] - a.calls[5] == 10);                           /* the 10 frees of SDK blocks (the 70000 ones) */
	CHECK(b.ticks[4] > a.ticks[4] && b.max_ticks[4] > 0);
	CHECK(b.cxx_declined[3] == a.cxx_declined[3] && b.cxx_declined[4] - a.cxx_declined[4] == 1);
	/* who spent the time: this one thread, and two call sites (the malloc loop's and the free loop's), 20 calls in all */
	struct ps5wl_route_who w[4];
	CHECK(ps5wl_route_who_threads(w, 4) == 1 && w[0].key == (uintptr_t)pthread_self() && w[0].calls == 20 && w[0].ticks > 0 && w[0].max_ticks > 0);
	const unsigned ns = ps5wl_route_who_sites(w, 4);
	CHECK(ns == 2 && w[0].calls + w[1].calls == 20 && w[0].ticks >= w[1].ticks && ps5wl_route_who_dropped() == 0);
}

static void sc_big_cap(void)
{
	const unsigned long spans = 24576;
	CHECK(ps5wl_slab_init(384ull << 20));
	static void *held[24576 * 7 + 100];
	unsigned long n = 0;
	for (;;) {
		void *p = ps5wl_slab_alloc(2048);   /* 7 blocks to a span */
		if (!p) break;
		CHECK(n < sizeof(held) / sizeof(held[0]));
		held[n++] = p;
	}
	struct ps5wl_slab_stats st;
	ps5wl_slab_stats(&st);
	CHECK(st.span_live == spans && st.registry_full == 0 && st.fallback_sdk == 0 && st.fallback_cap > 0);
	CHECK(n >= spans * 7 - 64);                    /* shards each leave a partly filled span per class: nothing more is lost */
	for (unsigned long i = 0; i < n; i++) CHECK(ps5wl_slab_usable(held[i]) >= 2048);
	for (unsigned long i = 0; i < n; i++) CHECK(ps5wl_slab_free(held[i]));
	ps5wl_slab_stats(&st);
	CHECK(st.alloc_n == st.free_n && st.registry_full == 0);
}

/* The large classes' 256 KiB spans may hold a quarter of the cap at most: the 16 KiB spans every small block needs are never crowded out by them. */
static void sc_large_cap(void)
{
	CHECK(ps5wl_slab_init(16 * MIB));
	static void *held[4096];
	unsigned n = 0;
	while (n < 4096) {
		void *p = ps5wl_slab_alloc(32768);   /* 7 blocks to a 256 KiB span */
		if (!p) break;
		held[n++] = p;
	}
	struct ps5wl_slab_stats st;
	ps5wl_slab_stats(&st);
	CHECK(n == 16u * 7u);                                     /* 4 MiB of large spans: 16 spans of 256 KiB, 7 blocks each */
	CHECK(st.span_live == 4 * MIB / PS5WL_SLAB_SPAN && st.fallback_cap > 0);
	void *small[1000];
	for (int i = 0; i < 1000; i++) CHECK((small[i] = ps5wl_slab_alloc(100)));   /* the rest of the cap is still the small classes' */
	for (int i = 0; i < 1000; i++) CHECK(ps5wl_slab_free(small[i]));
	for (unsigned i = 0; i < n; i++) CHECK(ps5wl_slab_free(held[i]));
}

/* Empty spans are pooled, not handed back: the second round of the same work asks the SDK allocator for nothing (a VM call per span on the console), and the pool is bounded. */
static void sc_pool(void)
{
	CHECK(ps5wl_slab_init(512 * MIB));
	static void *held[20000];
	struct ps5wl_slab_stats a, b, c;
	for (int round = 0; round < 3; round++) {
		for (int i = 0; i < 3000; i++) { held[i] = ps5wl_slab_alloc(i % 3 ? 100 : 30000); CHECK(held[i]); }
		for (int i = 0; i < 3000; i++) CHECK(ps5wl_slab_free(held[i]));
		if (round == 0) ps5wl_slab_stats(&a);
		if (round == 1) ps5wl_slab_stats(&b);
	}
	ps5wl_slab_stats(&c);
	CHECK(a.span_new > 0 && a.pool_spans > 0);                   /* the first round's empty spans were kept */
	CHECK(b.span_new == a.span_new && b.span_reused > 0);        /* the second round made no SDK call for spans: it reused them */
	CHECK(c.span_new == a.span_new && c.span_reused >= b.span_reused);
	CHECK(c.pool_spans <= 2048u + 256u * 16u);                   /* and the pool is bounded: 32 MiB of 16 KiB spans + 64 MiB of 256 KiB spans */
	CHECK(c.span_live - c.pool_spans <= 24 + 19 * 16 + 40);
}

static void sc_cap(void)
{
	CHECK(ps5wl_slab_init(8 * PS5WL_SLAB_SPAN));   /* eight spans */
	void *held[2000];
	unsigned n = 0;
	while (n < 2000) {
		void *p = ps5wl_slab_alloc(256);
		if (!p) break;
		held[n++] = p;
	}
	CHECK(n > 0 && n < 2000);   /* the cap stopped it, without a crash */
	struct ps5wl_slab_stats st;
	ps5wl_slab_stats(&st);
	CHECK(st.span_live <= 8 && st.fallback_cap > 0);
	for (unsigned i = 0; i < n; i++) CHECK(ps5wl_slab_free(held[i]));
	CHECK(ps5wl_slab_alloc(256));   /* and serving again once spans came back */
	/* the router falls back to the SDK allocator past the cap */
	void *big[3000];
	for (int i = 0; i < 3000; i++) { big[i] = ps5wl_malloc(256); CHECK(big[i]); memset(big[i], 0x5A, 256); }
	for (int i = 0; i < 3000; i++) ps5wl_free(big[i]);
}

struct storm {
	unsigned threads, rounds, working;
	atomic_uint go;
	pthread_mutex_t xlock;
	void *xptr[64];           /* hand-over slots: blocks freed by a different thread than the one that allocated them */
	size_t xsize[64];
	uint64_t xtag[64];
	atomic_uint failures;
	bool use_router;
};

static bool storm_large;   /* sc_storm_large: a quarter of the blocks are of the large classes */
static void *storm_worker(void *arg)
{
	struct { struct storm *s; unsigned id; } *a = arg;
	struct storm *s = a->s;
	uint64_t seed = 0x9E3779B97F4A7C15ull * (a->id + 1);
	struct blk { void *p; size_t n; uint64_t tag; } *w = calloc(s->working, sizeof(*w));
	while (!atomic_load(&s->go)) sched_yield();
	for (unsigned r = 0; r < s->rounds; r++) {
		const unsigned i = (unsigned)(rng_next(&seed) % s->working);
		if (w[i].p) {
			if (!stamp_ok(w[i].p, w[i].n, w[i].tag)) atomic_fetch_add(&s->failures, 1);
			if ((rng_next(&seed) & 3) == 0) {   /* a quarter of the frees go to another thread */
				const unsigned x = (unsigned)(rng_next(&seed) % 64);
				pthread_mutex_lock(&s->xlock);
				void *op = s->xptr[x]; size_t on = s->xsize[x]; uint64_t ot = s->xtag[x];
				s->xptr[x] = w[i].p; s->xsize[x] = w[i].n; s->xtag[x] = w[i].tag;
				pthread_mutex_unlock(&s->xlock);
				if (op) {
					if (!stamp_ok(op, on, ot)) atomic_fetch_add(&s->failures, 1);
					if (s->use_router) ps5wl_free(op); else if (!ps5wl_slab_free(op)) atomic_fetch_add(&s->failures, 1);
				}
			} else if (s->use_router) {
				ps5wl_free(w[i].p);
			} else if (!ps5wl_slab_free(w[i].p)) {
				atomic_fetch_add(&s->failures, 1);   /* a slab block the registry did not know */
			}
			w[i].p = NULL;
		}
		const uint64_t k = rng_next(&seed);
		size_t n = (k & 7) == 0 ? 1 + (k >> 8) % 2048 : 1 + (k >> 8) % 256;
		if (storm_large && (k & 24) == 0) n = 2049 + (k >> 8) % (PS5WL_SLAB_MAX - 2048);   /* every fourth block: a large class (2.5 .. 56 KiB) */
		void *p = s->use_router ? ps5wl_malloc(n) : ps5wl_slab_alloc(n);
		if (!p) { atomic_fetch_add(&s->failures, 1); continue; }
		if (((uintptr_t)p & 15) || (s->use_router ? ps5wl_malloc_usable_size(p) : ps5wl_slab_usable(p)) < n) atomic_fetch_add(&s->failures, 1);
		w[i].p = p; w[i].n = n; w[i].tag = k; stamp(p, n, k);
	}
	for (unsigned i = 0; i < s->working; i++) {
		if (!w[i].p) continue;
		if (!stamp_ok(w[i].p, w[i].n, w[i].tag)) atomic_fetch_add(&s->failures, 1);
		if (s->use_router) ps5wl_free(w[i].p); else ps5wl_slab_free(w[i].p);
	}
	free(w);
	return NULL;
}

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void run_storm(unsigned threads, unsigned rounds, bool router, double *seconds)
{
	static struct storm s;
	memset(&s, 0, sizeof(s));
	s.threads = threads; s.rounds = rounds; s.working = 512; s.use_router = router;
	pthread_mutex_init(&s.xlock, NULL);
	pthread_t th[64];
	struct { struct storm *s; unsigned id; } args[64];
	for (unsigned i = 0; i < threads; i++) { args[i].s = &s; args[i].id = i; CHECK(!pthread_create(&th[i], NULL, storm_worker, &args[i])); }
	const double t0 = now_s();
	atomic_store(&s.go, 1);
	for (unsigned i = 0; i < threads; i++) pthread_join(th[i], NULL);
	if (seconds) *seconds = now_s() - t0;
	for (unsigned x = 0; x < 64; x++) if (s.xptr[x]) { CHECK(stamp_ok(s.xptr[x], s.xsize[x], s.xtag[x])); if (router) ps5wl_free(s.xptr[x]); else ps5wl_slab_free(s.xptr[x]); }
	CHECK(atomic_load(&s.failures) == 0);
}

/* The large classes under threads: 256 KiB spans registered page by page, blocks freed by another thread, spans released and created again, nothing overlapping. */
static void sc_storm_large(void)
{
	CHECK(ps5wl_slab_init(512 * MIB));
	storm_large = true;
	double secs;
	run_storm(12, 150000, false, &secs);
	struct ps5wl_slab_stats st;
	ps5wl_slab_stats(&st);
	CHECK(st.alloc_n == st.free_n && st.double_frees == 0 && st.registry_full == 0 && st.fallback_sdk == 0);
	CHECK(st.span_new + st.span_reused > st.span_released);
	CHECK(st.span_live - st.pool_spans <= 32u * 24u + 4u * 19u * 16u);   /* everything is free: the retained span per shard and class, large ones in 4 shards */
	fprintf(stderr, "storm-large: %llu allocs in %.3f s, %llu spans created, %llu released, peak %llu (16 KiB units)\n", (unsigned long long)st.alloc_n, secs,
		(unsigned long long)st.span_new, (unsigned long long)st.span_released, (unsigned long long)st.span_peak);
}

static void sc_storm(void)
{
	CHECK(ps5wl_slab_init(256 * MIB));
	double secs;
	run_storm(12, 300000, false, &secs);   /* twelve threads, blocks of every class, a quarter of them freed by another thread */
	struct ps5wl_slab_stats st;
	ps5wl_slab_stats(&st);
	CHECK(st.alloc_n == st.free_n && st.alloc_n >= 12u * 300000u * 9 / 10);
	CHECK(st.double_frees == 0 && st.registry_full == 0 && st.fallback_sdk == 0);
	CHECK(st.span_live - st.pool_spans <= 32u * 24u);   /* everything is free: at most the one retained span per shard and class (the pool's empty spans are not live) */
	CHECK(st.span_new + st.span_reused > st.span_released);
	fprintf(stderr, "storm: %llu allocs in %.3f s, %llu spans created, %llu released, peak %llu\n", (unsigned long long)st.alloc_n, secs,
		(unsigned long long)st.span_new, (unsigned long long)st.span_released, (unsigned long long)st.span_peak);
}

/* spans come and go (a thread allocates a burst, frees all of it) while the others free blocks of spans that stay: the registry must never miss a live span */
static atomic_bool churn_stop;
static atomic_uint churn_failures;
static void *churn_burst(void *arg)
{
	(void)arg;
	enum { N = 1500 };
	void **b = malloc(N * sizeof(void *));
	while (!atomic_load(&churn_stop)) {
		for (int i = 0; i < N; i++) b[i] = ps5wl_slab_alloc(512);
		for (int i = 0; i < N; i++) if (b[i]) ps5wl_slab_free(b[i]);
	}
	free(b);
	return NULL;
}
static void *churn_steady(void *arg)
{
	(void)arg;
	void *held[64] = {0};
	uint64_t seed = (uint64_t)(uintptr_t)&held | 1;
	for (unsigned r = 0; r < 600000; r++) {
		const unsigned i = (unsigned)(rng_next(&seed) % 64);
		if (held[i] && !ps5wl_slab_free(held[i])) atomic_fetch_add(&churn_failures, 1);
		held[i] = ps5wl_slab_alloc(32 + (rng_next(&seed) % 4) * 16);
	}
	for (int i = 0; i < 64; i++) if (held[i]) ps5wl_slab_free(held[i]);
	return NULL;
}

/* a few thousand spans stay registered (long probe clusters) and readers look their blocks up without pause while the burst threads create and release spans,
 * which shifts registry entries: a lookup must never miss a live span */
#define FILLER_BLOCKS 35000
static void *filler[FILLER_BLOCKS];
static atomic_bool readers_stop;
static void *registry_reader(void *arg)
{
	uint64_t seed = (uint64_t)(uintptr_t)arg * 0x9E3779B97F4A7C15ull | 1;
	while (!atomic_load(&readers_stop)) {
		const unsigned i = (unsigned)(rng_next(&seed) % FILLER_BLOCKS);
		if (ps5wl_slab_usable(filler[i]) != 2048) atomic_fetch_add(&churn_failures, 1);
	}
	return NULL;
}

static void sc_registry(void)
{
	CHECK(ps5wl_slab_init(256 * MIB));
	for (unsigned i = 0; i < FILLER_BLOCKS; i++) CHECK((filler[i] = ps5wl_slab_alloc(2048)));
	pthread_t b[4], s[4], rd[6];
	for (int i = 0; i < 6; i++) CHECK(!pthread_create(&rd[i], NULL, registry_reader, (void *)(uintptr_t)(i + 1)));
	for (int i = 0; i < 4; i++) CHECK(!pthread_create(&b[i], NULL, churn_burst, NULL));
	for (int i = 0; i < 4; i++) CHECK(!pthread_create(&s[i], NULL, churn_steady, NULL));
	for (int i = 0; i < 4; i++) pthread_join(s[i], NULL);
	atomic_store(&churn_stop, true);
	for (int i = 0; i < 4; i++) pthread_join(b[i], NULL);
	atomic_store(&readers_stop, true);
	for (int i = 0; i < 6; i++) pthread_join(rd[i], NULL);
	CHECK(atomic_load(&churn_failures) == 0);
	struct ps5wl_slab_stats st;
	ps5wl_slab_stats(&st);
	CHECK(st.span_released > 100);
	for (unsigned i = 0; i < FILLER_BLOCKS; i++) CHECK(ps5wl_slab_free(filler[i]));
	ps5wl_slab_stats(&st);
	CHECK(st.alloc_n == st.free_n);
}

static void sc_router(void)
{
	CHECK(ps5wl_slab_init(64 * MIB));
	/* the router serves small blocks from the slab and everything else from the SDK allocator, and frees each where it came from */
	void *s = ps5wl_malloc(100), *c = ps5wl_calloc(10, 10), *m = ps5wl_malloc(70000);
	CHECK(s && c && m);
	CHECK(ps5wl_slab_usable(s) && ps5wl_slab_usable(c) && !ps5wl_slab_usable(m));
	for (int i = 0; i < 100; i++) CHECK(((unsigned char *)c)[i] == 0);
	CHECK(ps5wl_malloc_usable_size(s) >= 100 && ps5wl_malloc_usable_size(m) >= 60000);
	memset(s, 0x11, 100);
	/* calloc zeroes a recycled block */
	memset(c, 0xAA, 100);
	ps5wl_free(c);
	void *c2 = ps5wl_calloc(10, 10);
	CHECK(c2 == c);
	for (int i = 0; i < 100; i++) CHECK(((unsigned char *)c2)[i] == 0);
	/* realloc: within the class it stays, it grows into the next class (contents kept), and out of the slab past 56 KiB, and back */
	void *r = ps5wl_realloc(s, 90);
	CHECK(r == s);
	r = ps5wl_realloc(r, 500);
	CHECK(r != s && ps5wl_slab_usable(r) >= 500);
	for (int i = 0; i < 90; i++) CHECK(((unsigned char *)r)[i] == 0x11);
	r = ps5wl_realloc(r, 5000);   /* into a large slab class (5120) */
	CHECK(ps5wl_slab_usable(r) == 5120);
	for (int i = 0; i < 90; i++) CHECK(((unsigned char *)r)[i] == 0x11);
	r = ps5wl_realloc(r, 70000);   /* above the slab's top class: out to the SDK allocator */
	CHECK(!ps5wl_slab_usable(r));
	for (int i = 0; i < 90; i++) CHECK(((unsigned char *)r)[i] == 0x11);
	r = ps5wl_realloc(r, 40);   /* an SDK block that shrinks stays with the SDK allocator */
	CHECK(r);
	for (int i = 0; i < 40; i++) CHECK(((unsigned char *)r)[i] == 0x11);
	CHECK(ps5wl_realloc(r, 0) == NULL);   /* free and NULL, like the SDK's realloc(p, 0) */
	void *z = ps5wl_realloc(NULL, 33);
	CHECK(z && ps5wl_slab_usable(z));
	ps5wl_free(z);
	/* an SDK block is not ours: free, usable size and realloc go to the SDK allocator */
	void *sdk = malloc(64);
	CHECK(ps5wl_malloc_usable_size(sdk) >= 64);
	sdk = ps5wl_realloc(sdk, 80);
	CHECK(sdk && !ps5wl_slab_usable(sdk));
	ps5wl_free(sdk);
	ps5wl_free(m);
	ps5wl_free(c2);
	ps5wl_free(NULL);
	/* alignment: up to 16 bytes is the slab's, more is the SDK allocator's */
	void *p16 = ps5wl_memalign(16, 40), *p64 = ps5wl_memalign(64, 40), *q;
	CHECK(p16 && ps5wl_slab_usable(p16) && p64 && !ps5wl_slab_usable(p64) && ((uintptr_t)p64 & 63) == 0);
	CHECK(ps5wl_posix_memalign(&q, 8, 24) == 0 && ps5wl_slab_usable(q));
	ps5wl_free(q);
	void *al = ps5wl_aligned_alloc(16, 48);
	CHECK(al && ps5wl_slab_usable(al));
	ps5wl_free(al); ps5wl_free(p16); ps5wl_free(p64);
	/* the router under the storm, and the SDK allocator is called a small fraction as often */
	atomic_store(&sdk_calls, 0);
	double secs;
	run_storm(12, 200000, true, &secs);
	const unsigned long long sdk_n = atomic_load(&sdk_calls);
	fprintf(stderr, "router storm: %.3f s, SDK allocator calls %llu\n", secs, sdk_n);
	CHECK(sdk_n < 200000);   /* 2.4M operations, ~12% above 2 KiB: the rest never reach the SDK allocator's lock */
}

/* the same router storm through the SDK allocator alone (one mutex, as on the console) and then with the slab in front: printed, and the slab must not be
 * slower than the lock it replaces (a host's glibc lock is cheaper than the console's, so the margin here is a floor, not the expected gain) */
static void sc_compare(void)
{
	double sdk_s, slab_s;
	const unsigned threads = 12;
	run_storm(threads, 300000, true, &sdk_s);   /* the slab is not initialised: the router goes to the SDK allocator */
	CHECK(ps5wl_slab_init(256 * MIB));
	run_storm(threads, 300000, true, &slab_s);
	fprintf(stderr, "router storm, %u threads: SDK allocator alone %.3f s, with the slab %.3f s (%.1fx)\n", threads, sdk_s, slab_s, sdk_s / slab_s);
	CHECK(slab_s < sdk_s);
}


bool ps5wl_slab_test_reg_insert(uintptr_t base);
void ps5wl_slab_test_reg_remove(uintptr_t base);
bool ps5wl_slab_test_reg_find(uintptr_t base);

/* The registry alone, in its worst shape: 300 span addresses with one and the same home slot make a 300 entry probe cluster; every third key is removed and
 * re-inserted by a writer in a loop (each removal shifts the rest of the cluster back by one) while six readers, stalled in the middle of their probes, look
 * up the other keys.  A stable key must never be missed and an absent one (also of that home) never found. */
#define CLUSTER 300
static atomic_bool raw_stop;
static atomic_uint raw_failures;
static uintptr_t cluster_key[CLUSTER + 1];   /* [CLUSTER] is never inserted */
static unsigned home_of(uintptr_t base) { return ((uint32_t)(base >> 14) * 2654435761u) >> (32u - PS5WL_SLAB_REG_BITS); }   /* the registry's hash */
static __thread bool slow_probe;
static bool is_churned(uintptr_t b)   /* the keys the writer removes and re-inserts: every third, in address order */
{
	unsigned lo = 0, hi = CLUSTER;
	while (lo < hi) {
		const unsigned mid = (lo + hi) / 2;
		if (cluster_key[mid] < b) lo = mid + 1; else hi = mid;
	}
	return lo < CLUSTER && cluster_key[lo] == b && lo % 3 == 0;
}
/* The reader stalls right after reading a key the writer churns: the writer then removes it (or an earlier one), the keys behind it shift back one slot, and
 * the key being looked up is now in a slot the reader has already passed. */
void ps5wl_slab_test_probe(uintptr_t entry)
{
	if (slow_probe && entry && is_churned(entry)) {
		const struct timespec nap = { .tv_nsec = 2000 };
		nanosleep(&nap, NULL);
	}
}
static void *raw_reader(void *arg)
{
	slow_probe = true;
	uint64_t seed = (uint64_t)(uintptr_t)arg * 0x9E3779B97F4A7C15ull | 1;
	while (!atomic_load(&raw_stop)) {
		unsigned i = (unsigned)(rng_next(&seed) % CLUSTER);
		if (i % 3 == 0) i++;   /* a stable key */
		if (!ps5wl_slab_test_reg_find(cluster_key[i])) atomic_fetch_add(&raw_failures, 1);
		if (ps5wl_slab_test_reg_find(cluster_key[CLUSTER])) atomic_fetch_add(&raw_failures, 1);
	}
	return NULL;
}
static void sc_registry_raw(void)
{
	const unsigned target = home_of((uintptr_t)0x400000000ull);
	unsigned n = 0;
	for (uintptr_t base = 0x400000000ull; n <= CLUSTER; base += PS5WL_SLAB_SPAN)
		if (home_of(base) == target) cluster_key[n++] = base;
	for (unsigned i = 0; i < CLUSTER; i++) CHECK(ps5wl_slab_test_reg_insert(cluster_key[i]));
	for (unsigned i = 0; i < CLUSTER; i++) CHECK(ps5wl_slab_test_reg_find(cluster_key[i]));
	CHECK(!ps5wl_slab_test_reg_find(cluster_key[CLUSTER]));
	pthread_t rd[6];
	for (int i = 0; i < 6; i++) CHECK(!pthread_create(&rd[i], NULL, raw_reader, (void *)(uintptr_t)(i + 1)));
	const double until = now_s() + 2.0;
	uint64_t seed = 12345;
	unsigned cycles = 0;
	while (now_s() < until) {
		const unsigned i = 3 * (unsigned)(rng_next(&seed) % (CLUSTER / 3));
		ps5wl_slab_test_reg_remove(cluster_key[i]);
		CHECK(ps5wl_slab_test_reg_insert(cluster_key[i]));
		cycles++;
	}
	atomic_store(&raw_stop, true);
	for (int i = 0; i < 6; i++) pthread_join(rd[i], NULL);
	fprintf(stderr, "registry-raw: %u remove+insert cycles, %u lookups of a live key missed\n", cycles, atomic_load(&raw_failures));
	CHECK(atomic_load(&raw_failures) == 0);
	CHECK(cycles > 1000);
	for (unsigned i = 0; i < CLUSTER; i++) CHECK(ps5wl_slab_test_reg_find(cluster_key[i]));
	for (unsigned i = 0; i < CLUSTER; i++) ps5wl_slab_test_reg_remove(cluster_key[i]);
	for (unsigned i = 0; i <= CLUSTER; i++) CHECK(!ps5wl_slab_test_reg_find(cluster_key[i]));
}
static const char *only;   /* argv[1]: run just the scenarios whose name contains it (the sanitizer runs are slow) */

static int run(void (*fn)(void), const char *name)
{
	if (only && !strstr(name, only)) return 0;
	fflush(NULL);
	const pid_t pid = fork();
	if (!pid) { fn(); _exit(0); }
	int status = 0;
	waitpid(pid, &status, 0);
	const bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
	printf("%-10s %s\n", name, ok ? "ok" : "FAIL");
	return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
	int bad = 0;
	if (argc > 1) only = argv[1];
	bad += run(sc_basic, "basic");
	bad += run(sc_cap, "cap");
	bad += run(sc_pool, "pool");
	bad += run(sc_large_cap, "large-cap");
	bad += run(sc_big_cap, "big-cap");
	bad += run(sc_route_stats, "route-stats");
	bad += run(sc_storm, "storm");
	bad += run(sc_storm_large, "storm-large");
	bad += run(sc_registry, "registry");
	bad += run(sc_registry_raw, "registry-raw");
	bad += run(sc_router, "router");
	bad += run(sc_compare, "compare");
	if (bad) { puts("FAIL"); return 1; }
	puts("slab: ok");
	return 0;
}
