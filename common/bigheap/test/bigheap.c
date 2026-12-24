/* Host test of the page heaps and the heap router (common/bigheap).  Each scenario runs in a forked child because the heaps are process-global.
 *   cc -std=gnu11 -O1 -Wall -Wextra -Werror -pthread -I common/bigheap -o bigheap common/bigheap/test/bigheap.c common/bigheap/ps5wl_bigheap.c \
 *      common/bigheap/ps5wl_heap_route.c common/bigheap/ps5wl_slab.c && ./bigheap
 * The backend is mmap.  The SDK allocator (__real_* below) may only take back blocks libc made itself: any allocation through it fails the test. */
#define _GNU_SOURCE
#include "ps5wl_bigheap.h"
#include "ps5wl_heap_route.h"
#include "ps5wl_slab.h"

#include <errno.h>
#include <malloc.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* The SDK allocator: frees and usable sizes of libc's own blocks are allowed; an allocation through it is a domain-0 page on the console and fails the test. */
static void sdk_alloc_called(const char *what) { fprintf(stderr, "FAIL: the router allocated through the SDK allocator (%s)\n", what); _exit(1); }
void *__real_malloc(size_t n) { (void)n; sdk_alloc_called("malloc"); return NULL; }
void *__real_calloc(size_t c, size_t n) { (void)c; (void)n; sdk_alloc_called("calloc"); return NULL; }
void *__real_realloc(void *p, size_t n) { (void)p; (void)n; sdk_alloc_called("realloc"); return NULL; }
int __real_posix_memalign(void **o, size_t a, size_t n) { (void)o; (void)a; (void)n; sdk_alloc_called("posix_memalign"); return ENOMEM; }
void *__real_aligned_alloc(size_t a, size_t n) { (void)a; (void)n; sdk_alloc_called("aligned_alloc"); return NULL; }
void *__real_memalign(size_t a, size_t n) { (void)a; (void)n; sdk_alloc_called("memalign"); return NULL; }
void __real_free(void *p) { free(p); }
size_t __real_malloc_usable_size(void *p) { return malloc_usable_size(p); }

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); _exit(1); } } while (0)
#define MIB ((size_t)1 << 20)
#define D ps5wl_bigheap_direct
#define F ps5wl_bigheap_flexible

static atomic_uint commits, decommits;
static atomic_bool commit_fails, decommit_fails;

static int be_reserve(size_t len, void **base)
{
	char *raw = mmap(NULL, len + PS5WL_BIGHEAP_UNIT, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (raw == MAP_FAILED)
		return -1;
	*base = (void *)(((uintptr_t)raw + PS5WL_BIGHEAP_UNIT - 1) & ~(uintptr_t)(PS5WL_BIGHEAP_UNIT - 1));
	return 0;
}

static int be_commit(void *at, size_t len, uint64_t *cookie)
{
	if (atomic_load(&commit_fails) || mmap(at, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != at)
		return -1;
	memset(at, 0xA5, len);   /* fresh direct memory is not promised zero: calloc must not rely on it */
	*cookie = (uint64_t)(uintptr_t)at;
	atomic_fetch_add(&commits, 1);
	return 0;
}

static int be_decommit(void *at, size_t len, uint64_t cookie)
{
	CHECK(cookie == (uint64_t)(uintptr_t)at);
	if (atomic_load(&decommit_fails))
		return -1;
	/* the memory goes and the range stays reserved: a stale access now faults */
	CHECK(mmap(at, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == at);
	atomic_fetch_add(&decommits, 1);
	return 0;
}

static const struct ps5wl_bigheap_backend backend = { be_reserve, be_commit, be_decommit };

static void sc_basic(void)
{
	CHECK(!ps5wl_bigheap_alloc(D, MIB, 0));   /* off until initialised */
	CHECK(!ps5wl_bigheap_init(D, &backend, PS5WL_BIGHEAP_UNIT - 1, PS5WL_BIGHEAP_UNIT - 1));   /* under one unit: stays off */
	CHECK(ps5wl_bigheap_init(D, &backend, 256 * MIB, 256 * MIB));
	CHECK(!ps5wl_bigheap_init(D, &backend, 64 * MIB, 64 * MIB));   /* the first call wins */
	CHECK(commits == 0);   /* nothing is committed before a block asks */
	CHECK(!ps5wl_bigheap_alloc(D, 0, 0));
	CHECK(!ps5wl_bigheap_alloc(D, PS5WL_BIGHEAP_MAX_BLOCK + 1, 0));
	CHECK(!ps5wl_bigheap_alloc(D, MIB, 2 * PS5WL_BIGHEAP_UNIT) && !ps5wl_bigheap_alloc(D, MIB, 3 * PS5WL_BIGHEAP_PAGE));   /* above a unit, not a power of two */
	char *a = ps5wl_bigheap_alloc(D, 100000, 0), *b = ps5wl_bigheap_alloc(D, MIB, 0), *c = ps5wl_bigheap_alloc(D, PS5WL_BIGHEAP_MIN, 0);
	CHECK(a && b && c);
	CHECK(((uintptr_t)a % PS5WL_BIGHEAP_PAGE) == 0);
	CHECK(ps5wl_bigheap_usable(D, a) == 7 * PS5WL_BIGHEAP_PAGE);   /* 100000 B -> 7 pages of 16 KiB */
	CHECK(ps5wl_bigheap_usable(D, b) == MIB);
	CHECK(ps5wl_bigheap_owns(D, a) && ps5wl_bigheap_owns(D, a + 1000) && !ps5wl_bigheap_usable(D, a + 1000));
	CHECK(b >= a + 7 * PS5WL_BIGHEAP_PAGE && c >= b + MIB);   /* first fit, no overlap */
	memset(a, 1, 100000); memset(b, 2, MIB); memset(c, 3, PS5WL_BIGHEAP_MIN);
	CHECK(a[99999] == 1 && b[0] == 2 && c[0] == 3);
	int local = 0; void *heap = malloc(MIB);
	CHECK(!ps5wl_bigheap_owns(D, &local) && !ps5wl_bigheap_owns(D, heap) && !ps5wl_bigheap_free(D, heap) && !ps5wl_bigheap_free(D, NULL));
	free(heap);
	/* coalescing: free the middle, then both neighbours; the whole 3-block span is one run again */
	CHECK(ps5wl_bigheap_free(D, b));
	CHECK(ps5wl_bigheap_free(D, a));
	ps5wl_bigheap_flush(D);   /* freed blocks wait in the quarantine; the merge is what this scenario checks */
	char *ab = ps5wl_bigheap_alloc(D, 7 * PS5WL_BIGHEAP_PAGE + MIB, 0);
	CHECK(ab == a);   /* a and b merged into one free run at the start of the range */
	CHECK(ps5wl_bigheap_free(D, ab) && ps5wl_bigheap_free(D, c));
	CHECK(ps5wl_bigheap_free(D, c));   /* a double free of ours is ignored, never handed to the process allocator */
	struct ps5wl_bigheap_stats s;
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.live_bytes == 0 && s.units == 1 && s.map_n == 1 && s.unmap_n == 0 && s.alloc_n == 4 && s.free_n == 4);
	CHECK(s.budget_bytes == 256 * MIB && s.mapped_bytes == PS5WL_BIGHEAP_UNIT);
}

/* Memory goes back in units, not when a whole large chunk is empty: one small block that lives on pins only its own unit. */
static void sc_small_units(void)
{
	CHECK(ps5wl_bigheap_init(D, &backend, 64 * MIB, 64 * MIB));
	char *keep = ps5wl_bigheap_alloc(D, PS5WL_BIGHEAP_MIN, 0), *blocks[16];
	CHECK(keep);
	memset(keep, 0x5c, PS5WL_BIGHEAP_MIN);
	for (int i = 0; i < 16; i++) {
		CHECK((blocks[i] = ps5wl_bigheap_alloc(D, PS5WL_BIGHEAP_UNIT, 0)));
		memset(blocks[i], i, PS5WL_BIGHEAP_UNIT);
	}
	CHECK(blocks[0] == keep + PS5WL_BIGHEAP_MIN);   /* a block spans units: the units of the range are contiguous */
	struct ps5wl_bigheap_stats s;
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.units == 17 && s.mapped_bytes == 17 * PS5WL_BIGHEAP_UNIT && s.unmap_n == 0);
	for (int i = 0; i < 16; i++)
		CHECK(ps5wl_bigheap_free(D, blocks[i]));
	ps5wl_bigheap_flush(D);
	ps5wl_bigheap_stats(D, &s);
	/* all but the unit under `keep` and the eight units of slack are given back; the reservation stays */
	CHECK(s.units == 9 && s.unmap_n == 8 && decommits == 8 && s.mapped_bytes == 9 * PS5WL_BIGHEAP_UNIT && s.live_bytes == PS5WL_BIGHEAP_MIN);
	CHECK(keep[0] == 0x5c && keep[PS5WL_BIGHEAP_MIN - 1] == 0x5c);
	/* the given-back units are taken again when needed */
	char *big = ps5wl_bigheap_alloc(D, PS5WL_BIGHEAP_MAX_BLOCK, 0);
	CHECK(big && ps5wl_bigheap_owns(D, big));
	memset(big, 1, PS5WL_BIGHEAP_MAX_BLOCK);
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.units >= 17);
}

/* The budget is the bound: nothing else (no free-memory query) refuses a block. */
static void sc_budget(void)
{
	CHECK(ps5wl_bigheap_init(D, &backend, 64 * MIB, 64 * MIB));
	void *blocks[3];
	for (int i = 0; i < 3; i++)
		blocks[i] = ps5wl_bigheap_alloc(D, PS5WL_BIGHEAP_MAX_BLOCK, 0);   /* 32 MiB each: the third is over the budget */
	CHECK(blocks[0] && blocks[1] && !blocks[2]);
	struct ps5wl_bigheap_stats s;
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.units == 32 && s.fallback_cap == 1 && s.mapped_bytes == 64 * MIB);
	CHECK(ps5wl_bigheap_free(D, blocks[1]));   /* 2048 pages: over the quarantine bound, free at once, and all but the slack go back */
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.units == 24 && s.unmap_n == 8);
	CHECK((blocks[2] = ps5wl_bigheap_alloc(D, PS5WL_BIGHEAP_MAX_BLOCK, 0)) == blocks[1]);
}

/* Holding a budget commits all of it at once and keeps it: nothing is given back, nothing beyond it is taken. */
static void sc_hold(void)
{
	CHECK(ps5wl_bigheap_init(D, &backend, 64 * MIB, 0));
	CHECK(!ps5wl_bigheap_alloc(D, MIB, 0));   /* no budget yet: refused */
	CHECK(ps5wl_bigheap_hold(D, 16 * MIB) == 0 && commits == 8);
	struct ps5wl_bigheap_stats s;
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.units == 8 && s.budget_bytes == 16 * MIB);
	char *a = ps5wl_bigheap_alloc(D, 15 * MIB, 0);
	CHECK(a && !ps5wl_bigheap_alloc(D, 2 * MIB, 0));   /* the budget is the bound */
	memset(a, 9, 15 * MIB);
	CHECK(ps5wl_bigheap_free(D, a));
	ps5wl_bigheap_flush(D);
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.units == 8 && decommits == 0 && commits == 8);   /* held: the free units stay */
	CHECK(ps5wl_bigheap_alloc(D, 16 * MIB, 0) == a);
	/* a refused unit: what was committed stays, and that is the budget */
	atomic_store(&commit_fails, true);
	CHECK(ps5wl_bigheap_hold(D, 32 * MIB) == -ENOMEM);
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.units == 8 && s.budget_bytes == 16 * MIB);
	atomic_store(&commit_fails, false);
}

/* A refused commit is a refusal that backs off, and the heap recovers; a refused decommit keeps the unit. */
static void sc_backend_refusal(void)
{
	CHECK(ps5wl_bigheap_init(D, &backend, 64 * MIB, 64 * MIB));
	atomic_store(&commit_fails, true);
	CHECK(!ps5wl_bigheap_alloc(D, MIB, 0));
	struct ps5wl_bigheap_stats s;
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.fallback_map == 1 && s.map_failed == 1 && s.map_n == 0 && s.units == 0);
	for (int i = 0; i < 200; i++)
		CHECK(!ps5wl_bigheap_alloc(D, MIB, 0));   /* a refusal backs off: no kernel call per request */
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.map_failed == 1);
	atomic_store(&commit_fails, false);
	void *p = NULL;
	for (int i = 0; i < 300 && !p; i++)
		p = ps5wl_bigheap_alloc(D, MIB, 0);
	CHECK(p);   /* and it recovers once memory is back */
	char *x = ps5wl_bigheap_alloc(D, 32 * MIB, 0);
	CHECK(x);
	atomic_store(&decommit_fails, true);
	CHECK(ps5wl_bigheap_free(D, x));
	ps5wl_bigheap_flush(D);
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.unmap_failed >= 1 && s.unmap_n == 0 && s.units == 17);   /* every unit stays committed and free */
	atomic_store(&decommit_fails, false);
	char *y = ps5wl_bigheap_alloc(D, 32 * MIB, 0);
	CHECK(y == x);
	memset(y, 3, 32 * MIB);
}

/* The router's embedder hook: the scenarios enable what they need before the first call. */
static unsigned route_starts;
void ps5wl_heap_route_start(void) { route_starts++; }

/* The slab's spans from the page heaps, as the compositor wires them (compositor/src/backend/ps5/alloc_site.c). */
static void *span_alloc(size_t bytes)
{
	void *span = ps5wl_bigheap_alloc(D, bytes, bytes);
	return span ? span : ps5wl_bigheap_alloc(F, bytes, bytes);
}
static void span_free(void *span)
{
	if (!ps5wl_bigheap_free(D, span))
		(void)ps5wl_bigheap_free(F, span);
}
static const struct ps5wl_slab_spans spans = { span_alloc, span_free };

static void sc_router(void)
{
	CHECK(ps5wl_bigheap_init(D, &backend, 256 * MIB, 256 * MIB) && ps5wl_bigheap_init(F, &backend, 64 * MIB, 64 * MIB));
	CHECK(ps5wl_slab_init(64 * MIB, &spans));
	/* small blocks from the slab (its spans in the direct heap), large ones from the direct heap, both freed through the same call */
	void *small = ps5wl_malloc(1000), *large = ps5wl_malloc(200000);
	CHECK(route_starts == 1);
	CHECK(small && large && ps5wl_slab_usable(small) && ps5wl_bigheap_owns(D, small) && ps5wl_bigheap_owns(D, large));
	CHECK(ps5wl_malloc_usable_size(small) >= 1000 && ps5wl_malloc_usable_size(large) == 13 * PS5WL_BIGHEAP_PAGE);
	/* calloc zeroes a block that fresh memory filled with 0xA5 and a recycled one that held data */
	unsigned char *z = ps5wl_calloc(1, 300000);
	CHECK(ps5wl_bigheap_owns(D, z));
	for (size_t i = 0; i < 300000; i++)
		CHECK(z[i] == 0);
	memset(z, 7, 300000);
	ps5wl_free(z);
	z = ps5wl_calloc(300000, 1);
	for (size_t i = 0; i < 300000; i++)
		CHECK(z[i] == 0);
	errno = 0;
	CHECK(!ps5wl_calloc((size_t)1 << 62, 16) && errno == ENOMEM);   /* overflow: refused */
	/* realloc: grow across the threshold moves a slab block to a page block, contents kept, and back */
	unsigned char *r = ps5wl_malloc(5000);
	memset(r, 0x42, 5000);
	r = ps5wl_realloc(r, 150000);
	CHECK(ps5wl_bigheap_usable(D, r) >= 150000);
	for (int i = 0; i < 5000; i++)
		CHECK(r[i] == 0x42);
	void *same = ps5wl_realloc(r, 140000);   /* within the block and above half of it: in place */
	CHECK(same == r);
	r = ps5wl_realloc(r, 20000);   /* below the threshold: a slab block, contents kept */
	CHECK(ps5wl_slab_usable(r));
	for (int i = 0; i < 5000; i++)
		CHECK(r[i] == 0x42);
	ps5wl_free(r);
	void *big = ps5wl_malloc(MIB);
	CHECK(ps5wl_realloc(big, 0) == NULL);   /* realloc(p, 0) frees a big block and returns NULL, like this platform's libc */
	CHECK(ps5wl_bigheap_usable(D, big) == 0);
	/* aligned entry points: up to 4 KiB the slab's, above it whole pages up to a unit */
	void *m = NULL;
	CHECK(ps5wl_posix_memalign(&m, 4096, MIB) == 0 && ps5wl_bigheap_owns(D, m) && ((uintptr_t)m % 4096) == 0);
	ps5wl_free(m);
	void *al = ps5wl_aligned_alloc(65536, 4 * MIB);
	CHECK(al && ps5wl_bigheap_owns(D, al) && ((uintptr_t)al % 65536) == 0);
	ps5wl_free(al);
	al = ps5wl_memalign(PS5WL_BIGHEAP_UNIT, 100);
	CHECK(al && ((uintptr_t)al % PS5WL_BIGHEAP_UNIT) == 0);
	ps5wl_free(al);
	void *ma = ps5wl_memalign(16, 200000);
	CHECK(ma && ps5wl_bigheap_owns(D, ma));
	ps5wl_free(ma);
	CHECK(ps5wl_posix_memalign(&m, 3, 100) == EINVAL && ps5wl_posix_memalign(&m, 2 * PS5WL_BIGHEAP_UNIT, 100) == ENOMEM);
	/* a block libc made itself is not ours: its size and its free are libc's, realloc moves it into our heap */
	char *libc = malloc(64);
	memset(libc, 0x21, 64);
	CHECK(ps5wl_malloc_usable_size(libc) >= 64 && !ps5wl_free_owned(libc));
	libc = ps5wl_realloc(libc, 100000);
	CHECK(libc && ps5wl_bigheap_owns(D, libc) && libc[63] == 0x21);
	ps5wl_free(libc);
	ps5wl_free(malloc(32));
	ps5wl_free(small);
	ps5wl_free(large);
	ps5wl_free(z);
	ps5wl_free(NULL);
	ps5wl_bigheap_flush(D);
	struct ps5wl_bigheap_stats s;
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.live_bytes > 0);   /* only the slab's spans */
}

/* Every entry point with the direct heap full goes on to flexible memory, and with both full the request fails: never the SDK allocator (its stubs above end
 * the test). */
static void sc_no_sdk(void)
{
	CHECK(ps5wl_bigheap_init(D, &backend, 8 * MIB, 8 * MIB) && ps5wl_bigheap_init(F, &backend, 8 * MIB, 8 * MIB));
	CHECK(ps5wl_slab_init(4 * MIB, &spans));
	void *d = ps5wl_malloc(6 * MIB), *f = ps5wl_malloc(6 * MIB);   /* the direct heap's 8 MiB hold one; the second is flexible memory */
	CHECK(d && f && ps5wl_bigheap_owns(D, d) && ps5wl_bigheap_owns(F, f));
	/* the slab's spans and its declined blocks come from what is left of either heap */
	static void *held[8192];
	unsigned n = 0;
	for (; n < 8192; n++) {
		held[n] = ps5wl_malloc(1000);
		if (!held[n])
			break;
		CHECK(ps5wl_bigheap_owns(D, held[n]) || ps5wl_bigheap_owns(F, held[n]));
	}
	CHECK(n > 0 && n < 8192 && errno == ENOMEM);   /* both heaps full: refused */
	void *out = NULL;
	CHECK(!ps5wl_malloc(MIB) && !ps5wl_calloc(1, MIB) && !ps5wl_cxx_new(MIB) && !ps5wl_aligned_alloc(4096, MIB) && !ps5wl_memalign(64, MIB));
	CHECK(ps5wl_posix_memalign(&out, 64, MIB) == ENOMEM && !out);
	void *keep = held[0];
	CHECK(!ps5wl_realloc(keep, 3 * MIB) && ps5wl_slab_usable(keep));   /* a failed realloc keeps the block */
	for (unsigned i = 0; i < n; i++)
		ps5wl_free(held[i]);
	ps5wl_free(d);
	ps5wl_free(f);
	CHECK(ps5wl_malloc(MIB));   /* and serving again once memory came back */
}

struct worker { unsigned seed; int errors; };

static void *stress_main(void *arg)
{
	struct worker *w = arg;
	enum { SLOTS = 48 };
	struct { unsigned char *p; size_t n; unsigned char tag; } held[SLOTS] = {{0}};
	for (unsigned iter = 0; iter < 60000; iter++) {
		const unsigned i = rand_r(&w->seed) % SLOTS;
		if (held[i].p) {
			for (size_t k = 0; k < held[i].n; k += 4093)
				if (held[i].p[k] != held[i].tag || held[i].p[held[i].n - 1] != held[i].tag)
					w->errors++;
			if (rand_r(&w->seed) % 4 == 0 && held[i].n > 1000) {
				const size_t nn = (size_t)(rand_r(&w->seed) % 900000) + 1000;
				unsigned char *q = ps5wl_realloc(held[i].p, nn);
				if (!q) { w->errors++; continue; }
				const size_t keep = nn < held[i].n ? nn : held[i].n;
				for (size_t k = 0; k < keep; k += 4093)
					if (q[k] != held[i].tag) w->errors++;
				memset(q, held[i].tag, nn);
				held[i].p = q;
				held[i].n = nn;
				continue;
			}
			ps5wl_free(held[i].p);
			held[i].p = NULL;
		} else {
			const size_t n = (rand_r(&w->seed) % 8 == 0) ? (size_t)(rand_r(&w->seed) % 3000000) + 1000 : (size_t)(rand_r(&w->seed) % 400000) + 100;
			unsigned char *p = ps5wl_malloc(n);
			if (!p) { w->errors++; continue; }
			held[i].tag = (unsigned char)(rand_r(&w->seed) | 1);
			memset(p, held[i].tag, n);
			held[i].p = p;
			held[i].n = n;
		}
	}
	for (int i = 0; i < SLOTS; i++)
		ps5wl_free(held[i].p);
	return NULL;
}

static void sc_stress(void)
{
	CHECK(ps5wl_bigheap_init(D, &backend, 512 * MIB, 512 * MIB));
	pthread_t th[8];
	struct worker w[8];
	for (int i = 0; i < 8; i++) {
		w[i].seed = 100u + (unsigned)i;
		w[i].errors = 0;
		CHECK(!pthread_create(&th[i], NULL, stress_main, &w[i]));
	}
	for (int i = 0; i < 8; i++) {
		pthread_join(th[i], NULL);
		CHECK(w[i].errors == 0);
	}
	struct ps5wl_bigheap_stats s;
	ps5wl_bigheap_stats(D, &s);
	ps5wl_bigheap_flush(D);
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.live_bytes == 0 && s.units < s.units_peak && s.mapped_bytes == s.units * PS5WL_BIGHEAP_UNIT);   /* memory went back while the heap was in use */
	CHECK(s.map_n - s.unmap_n == s.units && commits - decommits == s.units);
	CHECK(s.poison_hits == 0 && s.double_frees == 0);   /* a heap used correctly never sees a changed stamp */
	CHECK(s.alloc_n > 20000 && s.alloc_n == s.free_n);
	printf("  stress: %llu big allocs, peak %llu MiB live, %llu units peak, %llu unit maps, %llu unmaps, fallbacks cap/map/busy/full %llu/%llu/%llu/%llu\n",
	       (unsigned long long)s.alloc_n, (unsigned long long)(s.live_peak >> 20), (unsigned long long)s.units_peak, (unsigned long long)s.map_n,
	       (unsigned long long)s.unmap_n, (unsigned long long)s.fallback_cap, (unsigned long long)s.fallback_map, (unsigned long long)s.fallback_busy,
	       (unsigned long long)s.fallback_full);
}

static void sc_cost(void)
{
	CHECK(ps5wl_bigheap_init(D, &backend, 512 * MIB, 512 * MIB));
	enum { N = 200000 };
	struct timespec t0, t1;
	void *p[64] = {0};
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (int i = 0; i < N; i++) {
		const int k = i & 63;
		if (p[k] && i >= 64) ps5wl_free(p[k]);
		p[k] = ps5wl_malloc(131072 + (size_t)k * 4096);
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);
	printf("  cost: %.0f ns per big malloc+free pair (heap router, 64 live blocks of 128-384 KiB)\n",
	       ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / N);
	for (int k = 0; k < 64; k++) ps5wl_free(p[k]);
}


/* A freed block is held back and stamped: a stale write into it is seen when its pages are handed out again, and the write cannot reach live data meanwhile. */
static void sc_quarantine(void)
{
	CHECK(ps5wl_bigheap_init(D, &backend, 64 * MIB, 64 * MIB));
	struct ps5wl_bigheap_stats s;
	/* two committed units with nothing in them */
	char *pad = ps5wl_bigheap_alloc(D, 8 * MIB, 0);
	CHECK(pad && ps5wl_bigheap_free(D, pad));
	ps5wl_bigheap_flush(D);
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.units == 4);   /* within the slack: kept */
	char *a = ps5wl_bigheap_alloc(D, MIB, 0), *keep = ps5wl_bigheap_alloc(D, MIB, 0);
	CHECK(a && keep && keep == a + MIB);
	memset(keep, 0x11, MIB);
	CHECK(ps5wl_bigheap_free_site(D, a, 0x1234));
	char *b = ps5wl_bigheap_alloc(D, MIB, 0);
	CHECK(b && b != a && b != keep);   /* the freed block is not handed out again while it is quarantined */
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.quarantine_pages == MIB / PS5WL_BIGHEAP_PAGE && s.poison_hits == 0);
	CHECK(ps5wl_bigheap_usable(D, a) == 0);   /* and it is not a live block any more */
	memset(a, 0x77, MIB);   /* the stale write */
	CHECK(keep[0] == 0x11 && keep[MIB - 1] == 0x11 && b[5] != 0x77);   /* it hit nothing live */
	ps5wl_bigheap_flush(D);
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.quarantine_pages == 0 && s.poison_hits == 0);   /* nobody has looked yet: the stamps are checked when the pages are handed out */
	char *again = ps5wl_bigheap_alloc(D, MIB, 0);
	CHECK(again == a);
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.poison_hits >= 1 && s.poison_val == 0x7777777777777777ull && s.poison_site == 0x1234);
	CHECK(s.poison_addr >= (uint64_t)(uintptr_t)a && s.poison_addr < (uint64_t)(uintptr_t)a + MIB);
	const uint64_t hits = s.poison_hits;
	/* a block freed and not written is not a hit, and a block that is written by its new owner before the next free is not either */
	memset(again, 0x33, MIB);
	CHECK(ps5wl_bigheap_free(D, again));
	ps5wl_bigheap_flush(D);
	char *third = ps5wl_bigheap_alloc(D, MIB, 0);
	CHECK(third == a);
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.poison_hits == hits);
	/* a double free while quarantined is counted and ignored: the block stays free exactly once */
	CHECK(ps5wl_bigheap_free(D, third));
	CHECK(ps5wl_bigheap_free(D, third));
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.double_frees == 1);
	ps5wl_bigheap_flush(D);
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.quarantine_pages == 0);
	ps5wl_bigheap_free(D, keep);
	ps5wl_bigheap_free(D, b);
	ps5wl_bigheap_flush(D);
	char *whole = ps5wl_bigheap_alloc(D, PS5WL_BIGHEAP_MAX_BLOCK, 0);
	CHECK(whole);
	CHECK(ps5wl_bigheap_free(D, whole));   /* quarantined: 2048 pages is over the 1024-page bound, so it is handed back at once */
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.quarantine_pages == 0 && s.units == 8);   /* all but the slack went back */
	/* the quarantine never costs capacity: with every other page taken, an allocation that fits only in quarantined space drains it */
	const uint64_t maps_before = s.map_n;
	char *x = ps5wl_bigheap_alloc(D, 4 * PS5WL_BIGHEAP_UNIT, 0), *y = ps5wl_bigheap_alloc(D, 4 * PS5WL_BIGHEAP_UNIT, 0);
	CHECK(x && y);
	CHECK(ps5wl_bigheap_free(D, x));   /* x is quarantined; y holds the other four units */
	char *z = ps5wl_bigheap_alloc(D, 4 * PS5WL_BIGHEAP_UNIT, 0);   /* fits only where x was: the quarantine drains, no new unit is committed */
	CHECK(z == x);
	ps5wl_bigheap_stats(D, &s);
	CHECK(s.map_n == maps_before && s.units == 8);
}
static const struct { const char *name; void (*fn)(void); } scenarios[] = {
	{ "basic", sc_basic }, { "small-units", sc_small_units }, { "budget", sc_budget }, { "backend-refusal", sc_backend_refusal },
	{ "hold", sc_hold }, { "no-sdk", sc_no_sdk },
	{ "router", sc_router }, { "stress", sc_stress }, { "cost", sc_cost }, { "quarantine", sc_quarantine },
};

int main(void)
{
	int failed = 0;
	for (size_t i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		fflush(stdout);
		const pid_t pid = fork();
		if (!pid) {
			scenarios[i].fn();
			fflush(stdout);
			_exit(0);
		}
		int st = 0;
		waitpid(pid, &st, 0);
		const int ok = WIFEXITED(st) && !WEXITSTATUS(st);
		printf("%s: %s\n", scenarios[i].name, ok ? "ok" : "FAILED");
		failed += !ok;
	}
	puts(failed ? "BIGHEAP FAIL" : "BIGHEAP PASS");
	return failed != 0;
}
