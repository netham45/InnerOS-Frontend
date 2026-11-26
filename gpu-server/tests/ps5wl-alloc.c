/* Host test of the ps5wl process allocator layer (gpu-server/alloc).
 *
 * Linked with GNU ld --wrap exactly like the compositor payload, so malloc(),
 * free() ... called from this file are the layer's, while __real_malloc is
 * glibc's (the baseline) and strdup/getline/realpath inside glibc return
 * genuine foreign pointers.
 *
 *   ps5wl-alloc correct          alignment, realloc, cross-thread free, foreign pointers
 *   ps5wl-alloc exhaust          small arena: exhaustion falls back to libc and recovers
 *   ps5wl-alloc stress [N [S]]   N workers (default 8) + one large malloc/free thread, S s per
 *                                implementation (default 3): glibc baseline vs the layer
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ps5wl_alloc.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <malloc.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern void *__real_malloc(size_t);
extern void *__real_calloc(size_t, size_t);
extern void *__real_realloc(void *, size_t);
extern void __real_free(void *);

static int failures;
#define CHECK(cond) do { if (!(cond)) { \
	fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)
/* A failed precondition would crash the rest of the test, so stop at once. */
#define REQUIRE(cond) do { if (!(cond)) { \
	fprintf(stderr, "FATAL %s:%d: %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)

static uint64_t now_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* ------------------------------------------------------------------ pre-main */

static void *premain_ptr;
static int premain_owned;

/* Mode selection before main without touching the allocator. */
static int cmdline_has(const char *word) {
	char buf[512];
	int fd = open("/proc/self/cmdline", O_RDONLY);
	if (fd < 0) return 0;
	ssize_t n = read(fd, buf, sizeof buf - 1);
	close(fd);
	if (n <= 0) return 0;
	buf[n] = 0;
	for (ssize_t i = 0; i < n; i += (ssize_t)strlen(buf + i) + 1)
		if (!strcmp(buf + i, word)) return 1;
	return 0;
}

/* Allocation before main must lazily initialise the layer (no malloc inside). */
__attribute__((constructor)) static void premain(void) {
	if (cmdline_has("exhaust")) return;   /* that mode configures the arena first */
	premain_ptr = malloc(100);
	if (premain_ptr) memset(premain_ptr, 0x5a, 100);
	premain_owned = ps5wl_alloc_owns(premain_ptr);
}

/* ------------------------------------------------------------------ correctness */

static void fill(void *p, size_t n, unsigned seed) {
	unsigned char *c = p;
	for (size_t i = 0; i < n; i += 61) c[i] = (unsigned char)(seed + i);
	if (n) c[n - 1] = (unsigned char)(seed ^ 0xa5);
}
/* the stride bytes below n (what survives a shrink) */
static int verify_prefix(const void *p, size_t n, unsigned seed) {
	const unsigned char *c = p;
	for (size_t i = 0; i < n; i += 61)
		if (c[i] != (unsigned char)(seed + i)) return 0;
	return 1;
}
static int verify(const void *p, size_t n, unsigned seed) {
	const unsigned char *c = p;
	return !n || (verify_prefix(p, n - 1, seed) && c[n - 1] == (unsigned char)(seed ^ 0xa5));
}

static void test_basic(void) {
	static const size_t sizes[] = {0, 1, 7, 8, 15, 16, 17, 24, 100, 1000, 4096, 65536, 131072,
		(size_t)1 << 20, PS5WL_ALLOC_MAX_SERVED, PS5WL_ALLOC_MAX_SERVED + 1, (size_t)12 << 20};
	for (size_t i = 0; i < sizeof sizes / sizeof *sizes; i++) {
		size_t n = sizes[i];
		void *p = malloc(n);
		REQUIRE(p != NULL);
		CHECK(((uintptr_t)p & (n > 8 ? 15 : 7)) == 0);   /* 8-byte blocks, like the SDK allocator's tiny class */
		CHECK(ps5wl_alloc_owns(p) == (n <= PS5WL_ALLOC_MAX_SERVED));
		CHECK(malloc_usable_size(p) >= n);
		fill(p, n, (unsigned)i);
		CHECK(verify(p, n, (unsigned)i));
		free(p);
	}
	CHECK(premain_ptr != NULL && premain_owned == 1);
	if (premain_ptr) {
		CHECK(((unsigned char *)premain_ptr)[99] == 0x5a);
		free(premain_ptr);
	}
	free(NULL);
	CHECK(malloc_usable_size(NULL) == 0);
	/* calloc: zeroed, also over recycled dirty memory; overflow rejected. */
	for (int round = 0; round < 3; round++) {
		unsigned char *p = malloc(5000);
		memset(p, 0xaa, 5000);
		free(p);
		unsigned char *z = calloc(50, 100);
		REQUIRE(z != NULL);
		for (int i = 0; i < 5000; i++) if (z[i]) { CHECK(0 && "calloc not zeroed"); break; }
		CHECK(ps5wl_alloc_owns(z));
		free(z);
	}
	errno = 0;
	volatile size_t huge = SIZE_MAX / 2;   /* runtime value: no constant-overflow diagnostic */
	CHECK(calloc(huge, 4) == NULL && errno == ENOMEM);
	void *big = calloc(1, (size_t)10 << 20);
	REQUIRE(big != NULL);
	CHECK(!ps5wl_alloc_owns(big));
	CHECK(((unsigned char *)big)[(10 << 20) - 1] == 0);
	free(big);
}

static void test_aligned(void) {
	static const size_t aligns[] = {8, 16, 32, 64, 4096, 65536, (size_t)1 << 20, (size_t)1 << 21, (size_t)1 << 24};
	static const size_t sizes[] = {1, 100, 5000, (size_t)1 << 20, PS5WL_ALLOC_MAX_SERVED};
	for (size_t a = 0; a < sizeof aligns / sizeof *aligns; a++)
		for (size_t s = 0; s < sizeof sizes / sizeof *sizes; s++) {
			size_t al = aligns[a], n = sizes[s];
			int served = al <= PS5WL_ALLOC_MAX_ALIGN && n <= PS5WL_ALLOC_MAX_SERVED;
			void *p = memalign(al, n);
			REQUIRE(p != NULL);
			CHECK(((uintptr_t)p & (al - 1)) == 0);
			CHECK(ps5wl_alloc_owns(p) == served);
			fill(p, n, 7);
			CHECK(verify(p, n, 7));
			free(p);
			p = aligned_alloc(al, n);
			REQUIRE(p != NULL);
			CHECK(((uintptr_t)p & (al - 1)) == 0);
			CHECK(ps5wl_alloc_owns(p) == served);
			free(p);
			void *q = (void *)1;
			CHECK(posix_memalign(&q, al, n) == 0);
			CHECK(q != (void *)1 && ((uintptr_t)q & (al - 1)) == 0);
			CHECK(ps5wl_alloc_owns(q) == served);
			free(q);
		}
	void *q = (void *)1;
	CHECK(posix_memalign(&q, 3, 10) == EINVAL);
	CHECK(posix_memalign(&q, 24, 10) == EINVAL);
	CHECK(q == (void *)1);
}

static void test_realloc(void) {
	/* grow through the served limit into libc, then shrink while staying in libc */
	static const size_t chain[] = {1, 24, 100, 5000, 70000, 1 << 20, 4 << 20, 8 << 20,
		9 << 20, 12 << 20, 40000, 100, 1, 3};
	unsigned char *p = realloc(NULL, chain[0]);
	REQUIRE(p != NULL);
	fill(p, chain[0], 1);
	size_t have = chain[0];
	for (size_t i = 1; i < sizeof chain / sizeof *chain; i++) {
		size_t n = chain[i];
		unsigned char *q = realloc(p, n);
		REQUIRE(q != NULL);
		CHECK(verify_prefix(q, have <= n ? have - 1 : n, 1));   /* surviving prefix (the old tail byte aside) */
		p = q;
		fill(p, n, 1);
		have = n;
		if (n <= PS5WL_ALLOC_MAX_SERVED && i < 8) CHECK(ps5wl_alloc_owns(p));
		if (n > PS5WL_ALLOC_MAX_SERVED) CHECK(!ps5wl_alloc_owns(p));
	}
	CHECK(!ps5wl_alloc_owns(p));      /* a libc block that shrank stays in libc */
	free(p);
	/* exact data preservation across the arena -> libc move, and shrink in the arena */
	unsigned char *a = malloc(3 << 20);
	REQUIRE(a != NULL && ps5wl_alloc_owns(a));
	for (size_t i = 0; i < (3u << 20); i++) a[i] = (unsigned char)(i * 7);
	unsigned char *b = realloc(a, 10 << 20);
	REQUIRE(b != NULL && !ps5wl_alloc_owns(b));
	for (size_t i = 0; i < (3u << 20); i++) if (b[i] != (unsigned char)(i * 7)) { CHECK(0 && "move lost data"); break; }
	unsigned char *c = realloc(b, 1000);
	REQUIRE(c != NULL);
	for (size_t i = 0; i < 1000; i++) if (c[i] != (unsigned char)(i * 7)) { CHECK(0 && "libc shrink lost data"); break; }
	free(c);
	a = malloc(1 << 20);
	REQUIRE(a != NULL);
	for (size_t i = 0; i < (1u << 20); i++) a[i] = (unsigned char)(i * 3);
	b = realloc(a, 64);
	REQUIRE(b != NULL && ps5wl_alloc_owns(b));
	for (size_t i = 0; i < 64; i++) if (b[i] != (unsigned char)(i * 3)) { CHECK(0 && "arena shrink lost data"); break; }
	free(b);
	/* realloc(p, 0) frees and returns NULL (libc behaviour this platform relies on) */
	a = malloc(40);
	CHECK(realloc(a, 0) == NULL);
	a = __real_malloc(40);
	free(realloc(a, 0));   /* foreign: libc decides what realloc(p, 0) returns */
	void *z = malloc(0);
	CHECK(z != NULL && ps5wl_alloc_owns(z));
	free(z);
}

static void test_foreign(void) {
	/* Pointers made inside glibc (not wrapped) and by the baseline allocator. */
	char *s = strdup("foreign pointer from glibc internals");
	REQUIRE(s != NULL);
	CHECK(!ps5wl_alloc_owns(s));
	CHECK(malloc_usable_size(s) >= strlen(s) + 1);
	s = realloc(s, 4000);           /* foreign realloc stays in libc */
	REQUIRE(s != NULL);
	CHECK(!ps5wl_alloc_owns(s) && strcmp(s, "foreign pointer from glibc internals") == 0);
	free(s);

	char *rp = realpath(".", NULL);
	REQUIRE(rp != NULL);
	CHECK(!ps5wl_alloc_owns(rp));
	free(rp);

	FILE *f = fopen("/proc/self/status", "r");
	REQUIRE(f != NULL);
	char *line = NULL;
	size_t cap = 0;
	CHECK(getline(&line, &cap, f) > 0);          /* glibc allocates `line` itself */
	CHECK(!ps5wl_alloc_owns(line));
	free(line);
	fclose(f);

	for (size_t n = 1; n < ((size_t)1 << 22); n *= 13) {
		void *p = __real_malloc(n);
		REQUIRE(p != NULL);
		memset(p, 0x33, n);
		CHECK(!ps5wl_alloc_owns(p));
		void *q = realloc(p, n + 1000);
		REQUIRE(q != NULL);
		CHECK(((unsigned char *)q)[n - 1] == 0x33);
		free(q);
		p = __real_calloc(3, n);
		CHECK(!ps5wl_alloc_owns(p));
		free(p);
	}
	/* an arena pointer is never accepted as foreign and vice versa */
	void *a = malloc(64);
	void *l = __real_malloc(64);
	CHECK(ps5wl_alloc_owns(a) && !ps5wl_alloc_owns(l));
	free(l);
	free(a);
}

struct xfer {
	void **slots;
	size_t count;
	atomic_size_t produced;
};

static void *producer(void *arg) {
	struct xfer *x = arg;
	uint64_t r = 88172645463325252ull;
	for (size_t i = 0; i < x->count; i++) {
		r ^= r << 13; r ^= r >> 7; r ^= r << 17;
		size_t n = 16 + (r % 3000) + ((i % 97 == 0) ? 200000 : 0);
		unsigned char *p = malloc(n);
		REQUIRE(p != NULL);
		memcpy(p, &n, sizeof n);
		fill(p + 8, n - 8, (unsigned)i);
		x->slots[i] = p;
		atomic_store_explicit(&x->produced, i + 1, memory_order_release);
	}
	return NULL;
}

static void *consumer(void *arg) {
	struct xfer *x = arg;
	for (size_t i = 0; i < x->count; i++) {
		while (atomic_load_explicit(&x->produced, memory_order_acquire) <= i)
			sched_yield();   /* test thread waiting for its producer, not product code */
		unsigned char *p = x->slots[i];
		size_t n;
		memcpy(&n, p, sizeof n);
		if (!verify(p + 8, n - 8, (unsigned)i)) { fprintf(stderr, "FATAL cross-thread corruption at %zu\n", i); exit(1); }
		free(p);
	}
	return NULL;
}

static void *dying_thread(void *arg) {
	void **out = arg;
	for (int i = 0; i < 2000; i++) {
		unsigned char *p = malloc(32 + (size_t)i * 5);
		REQUIRE(p != NULL);
		fill(p, 32 + (size_t)i * 5, (unsigned)i);
		out[i] = p;
	}
	return NULL;    /* thread ends owning live blocks: mimalloc abandons its heap */
}

static void test_threads(void) {
	for (int round = 0; round < 4; round++) {
		struct xfer x = {.count = 60000};
		x.slots = __real_malloc(x.count * sizeof(void *));
		REQUIRE(x.slots != NULL);
		pthread_t a, b;
		pthread_create(&a, NULL, producer, &x);
		pthread_create(&b, NULL, consumer, &x);
		pthread_join(a, NULL);
		pthread_join(b, NULL);
		__real_free(x.slots);
	}
	/* blocks outliving their allocating thread are freed from another thread */
	for (int round = 0; round < 8; round++) {
		void *blocks[2000];
		pthread_t t;
		pthread_create(&t, NULL, dying_thread, blocks);
		pthread_join(t, NULL);
		for (int i = 0; i < 2000; i++) {
			CHECK(ps5wl_alloc_owns(blocks[i]));
			CHECK(verify(blocks[i], 32 + (size_t)i * 5, (unsigned)i));
			free(blocks[i]);
		}
	}
	struct ps5wl_alloc_stats st;
	ps5wl_alloc_get_stats(&st);
	CHECK(st.misrouted == 0);
}

/* ps5wl_alloc_mi_stats: the census gets mimalloc's reserved/committed/commits lines, labels first, blanks squeezed */
struct mi_seen { int reserved, committed, commits, other; };
static void mi_seen_line(const char *line, void *arg) {
	struct mi_seen *s = arg;
	if (!strncmp(line, "reserved: ", 10)) s->reserved++;
	else if (!strncmp(line, "committed: ", 11)) s->committed++;
	else if (!strncmp(line, "commits: ", 9)) s->commits++;
	else if (strncmp(line, "touched: ", 9) && strncmp(line, "segments: ", 10) && strncmp(line, "arenas: ", 8) &&
	         strncmp(line, "mmaps: ", 7)) s->other++;
	if (strstr(line, "  ")) s->other++;
	printf("mi-stats: %s\n", line);
}

static void test_mi_stats(void) {
	struct mi_seen s = { 0 };
	ps5wl_alloc_mi_stats(mi_seen_line, &s);
	CHECK(s.reserved == 1 && s.committed == 1 && s.commits == 1 && s.other == 0);
}

static int run_correct(void) {
	struct ps5wl_alloc_stats st;
	ps5wl_alloc_get_stats(&st);
	CHECK(st.state == 2);
	CHECK(st.arena_bytes == ((size_t)PS5WL_ALLOC_ARENA_MIB << 20));
	/* placed at the hint, never in RADV's PS5 32-bit window [0x200000000, 0x300000000) or device-memory region [0x4000000000, 0x8000000000):
	 * a no-hint reservation landed in the window on the console (R55) and RADV could not create devices */
	CHECK(st.arena_base == 0x1000000000u);
	CHECK(!(st.arena_base < 0x300000000u && 0x200000000u < st.arena_base + st.arena_bytes));
	CHECK(!(st.arena_base < 0x8000000000u && 0x4000000000u < st.arena_base + st.arena_bytes));
	CHECK(ps5wl_alloc_configure(1 << 26) == -1);   /* too late: already initialised */
	test_basic();
	test_aligned();
	test_realloc();
	test_foreign();
	test_threads();
	test_mi_stats();
	ps5wl_alloc_get_stats(&st);
	CHECK(st.misrouted == 0);
	CHECK(st.fallback_exhausted == 0);
	printf("correct: arena %zu MiB, fallback_size=%lu fallback_init=%lu misrouted=%lu\n",
	       st.arena_bytes >> 20, st.fallback_size, st.fallback_init, st.misrouted);
	return failures;
}

/* ------------------------------------------------------------------ exhaustion */

static int run_exhaust(void) {
	CHECK(ps5wl_alloc_configure(0) == -1);
	CHECK(ps5wl_alloc_configure((size_t)128 << 20) == 0);   /* four 32 MiB blocks */
	unsigned char *small = malloc(300);                     /* first call initialises */
	REQUIRE(small != NULL);
	struct ps5wl_alloc_stats st;
	ps5wl_alloc_get_stats(&st);
	CHECK(st.state == 2 && st.arena_bytes == ((size_t)128 << 20));
	CHECK(ps5wl_alloc_owns(small));
	CHECK(ps5wl_alloc_configure((size_t)64 << 20) == -1);
	for (int i = 0; i < 300; i++) small[i] = (unsigned char)(i * 5);

	enum { MAXBLK = 64 };
	unsigned char *blk[MAXBLK];
	int in_arena = 0, in_libc = 0;
	for (int i = 0; i < MAXBLK; i++) {
		blk[i] = malloc(PS5WL_ALLOC_MAX_SERVED);
		REQUIRE(blk[i] != NULL);
		fill(blk[i], PS5WL_ALLOC_MAX_SERVED, (unsigned)i);
		if (ps5wl_alloc_owns(blk[i])) in_arena++; else in_libc++;
	}
	ps5wl_alloc_get_stats(&st);
	printf("exhaust: %d blocks of 8 MiB served by the 128 MiB arena, %d by libc (fallback_exhausted=%lu)\n",
	       in_arena, in_libc, st.fallback_exhausted);
	CHECK(in_arena >= 1 && in_libc >= 1);
	CHECK(st.fallback_exhausted >= (unsigned long)in_libc);
	CHECK(st.misrouted == 0);
	for (int i = 0; i < MAXBLK; i++) CHECK(verify(blk[i], PS5WL_ALLOC_MAX_SERVED, (unsigned)i));

	/* an arena block grows past the exhausted arena: moved to libc, data intact */
	unsigned char *grown = realloc(small, 6 << 20);
	REQUIRE(grown != NULL);
	for (int i = 0; i < 300; i++) if (grown[i] != (unsigned char)(i * 5)) { CHECK(0 && "realloc under exhaustion lost data"); break; }
	small = grown;
	/* small requests while the arena is full are served by one allocator or the other, validly */
	for (int i = 0; i < 1000; i++) {
		unsigned char *p = malloc(1 + (size_t)i * 37);
		REQUIRE(p != NULL);
		fill(p, 1 + (size_t)i * 37, 3);
		CHECK(verify(p, 1 + (size_t)i * 37, 3));
		free(p);
	}
	for (int i = 0; i < MAXBLK; i++) free(blk[i]);
	free(small);

	/* every arena block was returned: the arena serves again, up to the limit */
	void *again = malloc(PS5WL_ALLOC_MAX_SERVED);
	REQUIRE(again != NULL);
	CHECK(ps5wl_alloc_owns(again));
	free(again);
	void *tiny = malloc(24);
	CHECK(tiny != NULL && ps5wl_alloc_owns(tiny));
	free(tiny);
	ps5wl_alloc_get_stats(&st);
	CHECK(st.misrouted == 0);
	return failures;
}

/* ------------------------------------------------------------------ latency stress */

#define MAXTHREADS 64
#define SLOTS 1024
#define SUB 7
#define BUCKETS ((64 - SUB + 1) << SUB)

struct hist {
	uint64_t count, max, sum;
	uint64_t b[BUCKETS];
};

static inline unsigned bucket_of(uint64_t v) {
	if (v < (1u << SUB)) return (unsigned)v;
	unsigned e = 63 - (unsigned)__builtin_clzll(v);
	return ((e - SUB + 1) << SUB) | (unsigned)((v >> (e - SUB)) & ((1u << SUB) - 1));
}
static uint64_t bucket_floor(unsigned b) {
	if (b < (1u << SUB)) return b;
	unsigned e = (b >> SUB) + SUB - 1;
	return ((uint64_t)((1u << SUB) | (b & ((1u << SUB) - 1)))) << (e - SUB);
}
static inline void hist_add(struct hist *h, uint64_t v) {
	h->b[bucket_of(v)]++;
	h->count++;
	h->sum += v;
	if (v > h->max) h->max = v;
}
static void hist_merge(struct hist *to, const struct hist *from) {
	for (unsigned i = 0; i < BUCKETS; i++) to->b[i] += from->b[i];
	to->count += from->count;
	to->sum += from->sum;
	if (from->max > to->max) to->max = from->max;
}
static uint64_t hist_quantile(const struct hist *h, double q) {
	if (!h->count) return 0;
	uint64_t want = (uint64_t)((double)h->count * q);
	if (want >= h->count) want = h->count - 1;
	uint64_t seen = 0;
	for (unsigned i = 0; i < BUCKETS; i++) {
		seen += h->b[i];
		if (seen > want) return bucket_floor(i);
	}
	return h->max;
}

struct impl {
	const char *name;
	void *(*alloc)(size_t);
	void (*release)(void *);
};
static void *glibc_alloc(size_t n) { return __real_malloc(n); }
static void glibc_free(void *p) { __real_free(p); }
static void *layer_alloc(size_t n) { return ps5wl_malloc(n); }
static void layer_free(void *p) { ps5wl_free(p); }

struct run {
	const struct impl *impl;
	atomic_bool stop;
	atomic_uintptr_t slots[SLOTS];
	atomic_ulong corrupt;
};
struct worker {
	struct run *run;
	unsigned id;
	int large;
	struct hist ma, fr;
	pthread_t thread;
};
static struct worker workers[MAXTHREADS];
static struct hist agg_malloc, agg_free;

static inline uint64_t xs(uint64_t *s) {
	uint64_t x = *s;
	x ^= x << 13; x ^= x >> 7; x ^= x << 17;
	return *s = x;
}
static size_t pick_size(uint64_t r, uint64_t r2) {
	unsigned k = (unsigned)(r % 1000);
	if (k < 600) return 24 + r2 % 232;   /* >= 17: the tail byte must not overlap the 16-byte header */
	if (k < 850) return 256 + r2 % 3840;
	if (k < 950) return 4096 + r2 % 61440;
	if (k < 990) return 65536 + r2 % 983040;
	if (k < 999) return ((size_t)1 << 20) + r2 % ((size_t)3 << 20);
	return ((size_t)4 << 20) + r2 % ((size_t)4 << 20);
}

struct block_hdr {
	uint64_t magic;
	uint64_t size;
};
static inline uint64_t magic_of(const void *p, uint64_t size) {
	return ((uintptr_t)p * 0x9e3779b97f4a7c15ull) ^ (size * 0xff51afd7ed558ccdull) ^ 0x7777;
}

static void *stress_worker(void *arg) {
	struct worker *w = arg;
	struct run *run = w->run;
	const struct impl *im = run->impl;
	uint64_t seed = 0x1234567 + 7919u * (w->id + 1);
	while (!atomic_load_explicit(&run->stop, memory_order_relaxed)) {
		uint64_t r = xs(&seed), r2 = xs(&seed);
		size_t n = pick_size(r, r2);
		uint64_t t0 = now_ns();
		unsigned char *p = im->alloc(n);
		uint64_t t1 = now_ns();
		hist_add(&w->ma, t1 - t0);
		if (!p) { atomic_fetch_add(&run->corrupt, 1); continue; }
		struct block_hdr h = {magic_of(p, n), n};
		memcpy(p, &h, sizeof h);
		p[n - 1] = (unsigned char)h.magic;
		unsigned char *old = (unsigned char *)atomic_exchange_explicit(&run->slots[(r >> 20) % SLOTS],
		                                                               (uintptr_t)p, memory_order_acq_rel);
		if (old) {
			struct block_hdr oh;
			memcpy(&oh, old, sizeof oh);
			if (oh.magic != magic_of(old, oh.size) || old[oh.size - 1] != (unsigned char)oh.magic)
				atomic_fetch_add(&run->corrupt, 1);
			uint64_t t2 = now_ns();
			im->release(old);
			uint64_t t3 = now_ns();
			hist_add(&w->fr, t3 - t2);
		}
	}
	return NULL;
}

/* The pattern that stalls jemalloc: one thread repeatedly allocating and
 * releasing big buffers (above the layer's served limit, so libc handles
 * them), touching every page of each. */
static void *stress_large(void *arg) {
	struct worker *w = arg;
	struct run *run = w->run;
	const struct impl *im = run->impl;
	static const size_t sizes[] = {9 << 20, 12 << 20, 24 << 20, 16 << 20};
	unsigned i = 0;
	while (!atomic_load_explicit(&run->stop, memory_order_relaxed)) {
		size_t n = sizes[i++ % 4];
		uint64_t t0 = now_ns();
		unsigned char *p = im->alloc(n);
		uint64_t t1 = now_ns();
		hist_add(&w->ma, t1 - t0);
		if (!p) { atomic_fetch_add(&run->corrupt, 1); continue; }
		for (size_t off = 0; off < n; off += 4096) p[off] = 1;
		uint64_t t2 = now_ns();
		im->release(p);
		uint64_t t3 = now_ns();
		hist_add(&w->fr, t3 - t2);
	}
	return NULL;
}

static struct run run_state;

static void run_one(const struct impl *im, unsigned nworkers, double seconds) {
	struct run *run = &run_state;
	memset(run, 0, sizeof *run);
	run->impl = im;
	memset(workers, 0, sizeof workers);
	for (unsigned i = 0; i <= nworkers; i++) {
		workers[i].run = run;
		workers[i].id = i;
		workers[i].large = i == nworkers;
	}
	for (unsigned i = 0; i <= nworkers; i++)
		pthread_create(&workers[i].thread, NULL, workers[i].large ? stress_large : stress_worker, &workers[i]);
	struct timespec ts = {(time_t)seconds, (long)((seconds - (time_t)seconds) * 1e9)};
	nanosleep(&ts, NULL);
	atomic_store(&run->stop, true);
	for (unsigned i = 0; i <= nworkers; i++) pthread_join(workers[i].thread, NULL);
	for (unsigned i = 0; i < SLOTS; i++) {
		void *p = (void *)atomic_load(&run->slots[i]);
		if (p) im->release(p);
	}
	memset(&agg_malloc, 0, sizeof agg_malloc);
	memset(&agg_free, 0, sizeof agg_free);
	for (unsigned i = 0; i < nworkers; i++) {
		hist_merge(&agg_malloc, &workers[i].ma);
		hist_merge(&agg_free, &workers[i].fr);
	}
	CHECK(atomic_load(&run->corrupt) == 0);
	const struct hist *lm = &workers[nworkers].ma, *lf = &workers[nworkers].fr;
	printf("%-8s  malloc  n=%-9" PRIu64 " p50=%-6" PRIu64 " p99=%-6" PRIu64 " p99.9=%-7" PRIu64
	       " p99.99=%-8" PRIu64 " max=%-10" PRIu64 "\n", im->name, agg_malloc.count,
	       hist_quantile(&agg_malloc, 0.5), hist_quantile(&agg_malloc, 0.99),
	       hist_quantile(&agg_malloc, 0.999), hist_quantile(&agg_malloc, 0.9999), agg_malloc.max);
	printf("%-8s  free    n=%-9" PRIu64 " p50=%-6" PRIu64 " p99=%-6" PRIu64 " p99.9=%-7" PRIu64
	       " p99.99=%-8" PRIu64 " max=%-10" PRIu64 "\n", im->name, agg_free.count,
	       hist_quantile(&agg_free, 0.5), hist_quantile(&agg_free, 0.99),
	       hist_quantile(&agg_free, 0.999), hist_quantile(&agg_free, 0.9999), agg_free.max);
	printf("%-8s  large   n=%-9" PRIu64 " malloc max=%-10" PRIu64 " free max=%-10" PRIu64
	       " (ns; worker ops/s %.0f)\n", im->name, lm->count, lm->max, lf->max,
	       (double)(agg_malloc.count + agg_free.count) / seconds);
	fflush(stdout);
}

static int run_stress(unsigned nworkers, double seconds) {
	if (nworkers < 1 || nworkers > MAXTHREADS - 1) nworkers = 8;
	/* timer floor: two back-to-back clock reads, part of every figure below */
	struct hist floor_h;
	memset(&floor_h, 0, sizeof floor_h);
	for (int i = 0; i < 200000; i++) { uint64_t a = now_ns(); uint64_t b = now_ns(); hist_add(&floor_h, b - a); }
	printf("timer floor (clock_gettime pair): p50=%" PRIu64 " ns p99.99=%" PRIu64 " ns\n",
	       hist_quantile(&floor_h, 0.5), hist_quantile(&floor_h, 0.9999));
	printf("%u mixed-size workers + 1 large-block thread, %.1f s per implementation, latencies in ns\n",
	       nworkers, seconds);
	static const struct impl glibc = {"glibc", glibc_alloc, glibc_free};
	static const struct impl layer = {"ps5wl", layer_alloc, layer_free};
	ps5wl_malloc(1);   /* initialise outside the measured region */
	run_one(&glibc, nworkers, seconds);
	run_one(&layer, nworkers, seconds);
	struct ps5wl_alloc_stats st;
	ps5wl_alloc_get_stats(&st);
	printf("layer counters: fallback_size=%lu fallback_exhausted=%lu fallback_init=%lu misrouted=%lu\n",
	       st.fallback_size, st.fallback_exhausted, st.fallback_init, st.misrouted);
	CHECK(st.misrouted == 0);
	CHECK(st.fallback_exhausted == 0);   /* the arena is sized for this workload */
	return failures;
}

int main(int argc, char **argv) {
	const char *mode = argc > 1 ? argv[1] : "correct";
	int bad;
	if (!strcmp(mode, "correct")) bad = run_correct();
	else if (!strcmp(mode, "exhaust")) bad = run_exhaust();
	else if (!strcmp(mode, "stress"))
		bad = run_stress(argc > 2 ? (unsigned)atoi(argv[2]) : 8, argc > 3 ? atof(argv[3]) : 3.0);
	else {
		fprintf(stderr, "usage: %s correct|exhaust|stress [workers [seconds]]\n", argv[0]);
		return 2;
	}
	if (bad) {
		fprintf(stderr, "ps5wl-alloc %s: %d failure(s)\n", mode, bad);
		return 1;
	}
	printf("ps5wl-alloc %s: PASS\n", mode);
	return 0;
}
