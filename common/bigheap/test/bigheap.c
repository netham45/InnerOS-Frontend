/* Host test of the large-block heap and the heap router (common/bigheap).  Each scenario runs in a forked child because the heap is process-global.
 *   cc -std=gnu11 -O1 -Wall -Wextra -Werror -pthread -I common/bigheap -o bigheap common/bigheap/test/bigheap.c common/bigheap/ps5wl_bigheap.c \
 *      common/bigheap/ps5wl_heap_route.c common/bigheap/ps5wl_slab.c && ./bigheap   (the slab is linked but not enabled here: the router then skips it; test/slab.c covers it)
 * The backend is mmap; the SDK allocator the router falls back to is glibc's (__real_* below). */
#define _GNU_SOURCE
#include "ps5wl_bigheap.h"
#include "ps5wl_heap_route.h"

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

void *__real_malloc(size_t n) { return malloc(n); }
void *__real_calloc(size_t c, size_t n) { return calloc(c, n); }
void *__real_realloc(void *p, size_t n) { return realloc(p, n); }
void __real_free(void *p) { free(p); }
int __real_posix_memalign(void **o, size_t a, size_t n) { return posix_memalign(o, a, n); }
void *__real_aligned_alloc(size_t a, size_t n) { return aligned_alloc(a, n); }
void *__real_memalign(size_t a, size_t n) { return memalign(a, n); }
size_t __real_malloc_usable_size(void *p) { return malloc_usable_size(p); }

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); _exit(1); } } while (0)
#define MIB ((size_t)1 << 20)

static uint64_t head_room = UINT64_MAX;
static atomic_uint maps, unmaps;

static int be_map(size_t len, void **base, uint64_t *cookie)
{
	char *raw = mmap(NULL, len + 2 * MIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (raw == MAP_FAILED)
		return -1;
	char *at = (char *)(((uintptr_t)raw + 2 * MIB - 1) & ~(uintptr_t)(2 * MIB - 1));
	memset(at, 0xA5, len);   /* fresh direct memory is not promised zero: calloc must not rely on it */
	*base = at;
	*cookie = (uint64_t)(uintptr_t)raw;
	atomic_fetch_add(&maps, 1);
	return 0;
}

static void be_unmap(void *base, size_t len, uint64_t cookie)
{
	(void)base;
	(void)len;
	munmap((void *)(uintptr_t)cookie, len + 2 * MIB);
	atomic_fetch_add(&unmaps, 1);
}

static uint64_t be_headroom(void) { return head_room; }
static const struct ps5wl_bigheap_backend backend = { be_map, be_unmap, be_headroom };

static void sc_basic(void)
{
	CHECK(!ps5wl_bigheap_alloc(MIB, 0));   /* off until initialised */
	CHECK(ps5wl_bigheap_init(&backend, 256 * MIB, 0));
	CHECK(!ps5wl_bigheap_init(&backend, 1 * MIB, 0));   /* the first call wins */
	CHECK(!ps5wl_bigheap_alloc(PS5WL_BIGHEAP_MIN - 1, 0));
	CHECK(!ps5wl_bigheap_alloc(PS5WL_BIGHEAP_CHUNK + 1, 0));
	CHECK(!ps5wl_bigheap_alloc(MIB, 2 * PS5WL_BIGHEAP_PAGE));
	char *a = ps5wl_bigheap_alloc(100000, 0), *b = ps5wl_bigheap_alloc(MIB, 0), *c = ps5wl_bigheap_alloc(PS5WL_BIGHEAP_MIN, 0);
	CHECK(a && b && c);
	CHECK(((uintptr_t)a % PS5WL_BIGHEAP_PAGE) == 0);
	CHECK(ps5wl_bigheap_usable(a) == 7 * PS5WL_BIGHEAP_PAGE);   /* 100000 B -> 7 pages of 16 KiB */
	CHECK(ps5wl_bigheap_usable(b) == MIB);
	CHECK(ps5wl_bigheap_owns(a) && ps5wl_bigheap_owns(a + 1000) && !ps5wl_bigheap_usable(a + 1000));
	CHECK(b >= a + 7 * PS5WL_BIGHEAP_PAGE && c >= b + MIB);   /* first fit, no overlap */
	memset(a, 1, 100000); memset(b, 2, MIB); memset(c, 3, PS5WL_BIGHEAP_MIN);
	CHECK(a[99999] == 1 && b[0] == 2 && c[0] == 3);
	int local = 0; void *heap = malloc(MIB);
	CHECK(!ps5wl_bigheap_owns(&local) && !ps5wl_bigheap_owns(heap) && !ps5wl_bigheap_free(heap) && !ps5wl_bigheap_free(NULL));
	free(heap);
	/* coalescing: free the middle, then both neighbours; the whole 3-block span is one run again */
	CHECK(ps5wl_bigheap_free(b));
	CHECK(ps5wl_bigheap_free(a));
	ps5wl_bigheap_flush();   /* freed blocks wait in the quarantine; the merge is what this scenario checks */
	char *ab = ps5wl_bigheap_alloc(7 * PS5WL_BIGHEAP_PAGE + MIB, 0);
	CHECK(ab == a);   /* a and b merged into one free run at the start of the chunk */
	CHECK(ps5wl_bigheap_free(ab) && ps5wl_bigheap_free(c));
	CHECK(ps5wl_bigheap_free(c));   /* a double free of ours is ignored, never handed to the process allocator */
	struct ps5wl_bigheap_stats s;
	ps5wl_bigheap_stats(&s);
	CHECK(s.live_bytes == 0 && s.chunks == 1 && s.map_n == 1 && s.unmap_n == 0 && s.alloc_n == 4 && s.free_n == 4);
}

static void sc_cap_and_release(void)
{
	CHECK(ps5wl_bigheap_init(&backend, 2 * PS5WL_BIGHEAP_CHUNK, 0));
	void *blocks[3];
	for (int i = 0; i < 3; i++)
		blocks[i] = ps5wl_bigheap_alloc(PS5WL_BIGHEAP_CHUNK, 0);   /* a whole chunk each: the third is over the cap */
	CHECK(blocks[0] && blocks[1] && !blocks[2]);
	struct ps5wl_bigheap_stats s;
	ps5wl_bigheap_stats(&s);
	CHECK(s.chunks == 2 && s.fallback_cap == 1);
	CHECK(ps5wl_bigheap_free(blocks[1]));   /* the other chunk is full: this empty one is kept (no map/unmap around every burst) */
	ps5wl_bigheap_stats(&s);
	CHECK(s.chunks == 2 && s.unmap_n == 0);
	CHECK(ps5wl_bigheap_free(blocks[0]));   /* now the other chunk is free too: one goes back, the last stays */
	ps5wl_bigheap_flush();
	ps5wl_bigheap_stats(&s);
	CHECK(s.chunks == 1 && s.unmap_n == 1 && s.mapped_bytes == PS5WL_BIGHEAP_CHUNK);
	void *again = ps5wl_bigheap_alloc(MIB, 0);
	ps5wl_bigheap_stats(&s);
	CHECK(again && s.map_n == 2);
}

static void sc_headroom(void)
{
	CHECK(ps5wl_bigheap_init(&backend, 256 * MIB, 100 * MIB));
	head_room = 120 * MIB;   /* a chunk (32 MiB) + the 100 MiB reserve does not fit */
	CHECK(!ps5wl_bigheap_alloc(MIB, 0));
	struct ps5wl_bigheap_stats s;
	ps5wl_bigheap_stats(&s);
	CHECK(s.fallback_headroom == 1 && s.map_n == 0);
	for (int i = 0; i < 300; i++)
		CHECK(!ps5wl_bigheap_alloc(MIB, 0));   /* a refusal backs off: no kernel call per request */
	head_room = UINT64_MAX;
	void *p = NULL;
	for (int i = 0; i < 300 && !p; i++)
		p = ps5wl_bigheap_alloc(MIB, 0);
	CHECK(p);   /* and it recovers once headroom is back */
}

static void sc_router(void)
{
	CHECK(ps5wl_bigheap_init(&backend, 256 * MIB, 0));
	/* small stays with the process allocator, large goes to the big heap, both free through the same call */
	void *small = ps5wl_malloc(1000), *large = ps5wl_malloc(200000);
	CHECK(small && large && !ps5wl_bigheap_owns(small) && ps5wl_bigheap_owns(large));
	CHECK(ps5wl_malloc_usable_size(small) >= 1000 && ps5wl_malloc_usable_size(large) == 13 * PS5WL_BIGHEAP_PAGE);
	/* calloc zeroes a block that fresh memory filled with 0xA5 and a recycled one that held data */
	unsigned char *z = ps5wl_calloc(1, 300000);
	CHECK(ps5wl_bigheap_owns(z));
	for (size_t i = 0; i < 300000; i++)
		CHECK(z[i] == 0);
	memset(z, 7, 300000);
	ps5wl_free(z);
	z = ps5wl_calloc(300000, 1);
	for (size_t i = 0; i < 300000; i++)
		CHECK(z[i] == 0);
	CHECK(!ps5wl_calloc((size_t)1 << 62, 16));   /* overflow: the process allocator refuses */
	/* realloc: grow across the threshold moves a libc block to the big heap, contents kept */
	unsigned char *r = ps5wl_malloc(5000);
	memset(r, 0x42, 5000);
	r = ps5wl_realloc(r, 150000);
	CHECK(ps5wl_bigheap_owns(r));
	for (int i = 0; i < 5000; i++)
		CHECK(r[i] == 0x42);
	void *same = ps5wl_realloc(r, 140000);   /* within the block and above half of it: in place */
	CHECK(same == r);
	r = ps5wl_realloc(r, 70000);   /* below half of the 144 KiB... block of 9 pages: 70000 is above half (73728/2), so still in place */
	r = ps5wl_realloc(r, 20000);   /* below the threshold: leaves the big heap, contents kept */
	CHECK(!ps5wl_bigheap_owns(r));
	for (int i = 0; i < 5000; i++)
		CHECK(r[i] == 0x42);
	ps5wl_free(r);
	void *big = ps5wl_malloc(MIB);
	CHECK(ps5wl_realloc(big, 0) == NULL);   /* realloc(p, 0) frees a big block and returns NULL, like this platform's libc */
	CHECK(ps5wl_bigheap_usable(big) == 0);
	/* aligned entry points */
	void *m = NULL;
	CHECK(ps5wl_posix_memalign(&m, 4096, MIB) == 0 && ps5wl_bigheap_owns(m) && ((uintptr_t)m % 4096) == 0);
	ps5wl_free(m);
	void *al = ps5wl_aligned_alloc(65536, 4 * MIB);   /* above the page: the process allocator */
	CHECK(al && !ps5wl_bigheap_owns(al) && ((uintptr_t)al % 65536) == 0);
	ps5wl_free(al);
	void *ma = ps5wl_memalign(16, 200000);
	CHECK(ma && ps5wl_bigheap_owns(ma));
	ps5wl_free(ma);
	CHECK(ps5wl_posix_memalign(&m, 3, 100) != 0);   /* invalid alignment is the SDK allocator's error */
	ps5wl_free(small);
	ps5wl_free(large);
	ps5wl_free(z);
	ps5wl_free(NULL);
	struct ps5wl_bigheap_stats s;
	ps5wl_bigheap_stats(&s);
	CHECK(s.live_bytes == 0);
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
	CHECK(ps5wl_bigheap_init(&backend, 512 * MIB, 0));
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
	ps5wl_bigheap_stats(&s);
	ps5wl_bigheap_flush();
	ps5wl_bigheap_stats(&s);
	CHECK(s.live_bytes == 0 && s.chunks == 1);
	CHECK(s.poison_hits == 0 && s.double_frees == 0);   /* a heap used correctly never sees a changed stamp */
	CHECK(s.alloc_n > 20000 && s.alloc_n == s.free_n);
	printf("  stress: %llu big allocs, peak %llu MiB live, %llu chunk maps, %llu unmaps, fallbacks cap/headroom/busy/full %llu/%llu/%llu/%llu\n",
	       (unsigned long long)s.alloc_n, (unsigned long long)(s.live_peak >> 20), (unsigned long long)s.map_n, (unsigned long long)s.unmap_n,
	       (unsigned long long)s.fallback_cap, (unsigned long long)s.fallback_headroom, (unsigned long long)s.fallback_busy, (unsigned long long)s.fallback_full);
}

static void sc_cost(void)
{
	CHECK(ps5wl_bigheap_init(&backend, 512 * MIB, 0));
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
	CHECK(ps5wl_bigheap_init(&backend, 64 * MIB, 0));
	struct ps5wl_bigheap_stats s;
	char *a = ps5wl_bigheap_alloc(MIB, 0), *keep = ps5wl_bigheap_alloc(MIB, 0);
	CHECK(a && keep && keep == a + MIB);
	memset(keep, 0x11, MIB);
	CHECK(ps5wl_bigheap_free_site(a, 0x1234));
	char *b = ps5wl_bigheap_alloc(MIB, 0);
	CHECK(b && b != a && b != keep);   /* the freed block is not handed out again while it is quarantined */
	ps5wl_bigheap_stats(&s);
	CHECK(s.quarantine_pages == MIB / PS5WL_BIGHEAP_PAGE && s.poison_hits == 0);
	CHECK(ps5wl_bigheap_usable(a) == 0);   /* and it is not a live block any more */
	memset(a, 0x77, MIB);   /* the stale write */
	CHECK(keep[0] == 0x11 && keep[MIB - 1] == 0x11 && b[5] != 0x77);   /* it hit nothing live */
	ps5wl_bigheap_flush();
	ps5wl_bigheap_stats(&s);
	CHECK(s.quarantine_pages == 0 && s.poison_hits == 0);   /* nobody has looked yet: the stamps are checked when the pages are handed out */
	char *again = ps5wl_bigheap_alloc(MIB, 0);
	CHECK(again == a);
	ps5wl_bigheap_stats(&s);
	CHECK(s.poison_hits >= 1 && s.poison_val == 0x7777777777777777ull && s.poison_site == 0x1234);
	CHECK(s.poison_addr >= (uint64_t)(uintptr_t)a && s.poison_addr < (uint64_t)(uintptr_t)a + MIB);
	const uint64_t hits = s.poison_hits;
	/* a block freed and not written is not a hit, and a block that is written by its new owner before the next free is not either */
	memset(again, 0x33, MIB);
	CHECK(ps5wl_bigheap_free(again));
	ps5wl_bigheap_flush();
	char *third = ps5wl_bigheap_alloc(MIB, 0);
	CHECK(third == a);
	ps5wl_bigheap_stats(&s);
	CHECK(s.poison_hits == hits);
	/* a double free while quarantined is counted and ignored: the block stays free exactly once */
	CHECK(ps5wl_bigheap_free(third));
	CHECK(ps5wl_bigheap_free(third));
	ps5wl_bigheap_stats(&s);
	CHECK(s.double_frees == 1);
	ps5wl_bigheap_flush();
	ps5wl_bigheap_stats(&s);
	CHECK(s.quarantine_pages == 0);
	/* the quarantine never costs capacity: with every other page taken, an allocation that fits only in quarantined space drains it */
	ps5wl_bigheap_free(keep);
	ps5wl_bigheap_free(b);
	ps5wl_bigheap_flush();
	char *whole = ps5wl_bigheap_alloc(PS5WL_BIGHEAP_CHUNK, 0);   /* the whole chunk */
	CHECK(whole);
	CHECK(ps5wl_bigheap_free(whole));   /* quarantined: 2048 pages is over the 1024-page bound, so it is handed back at once */
	ps5wl_bigheap_stats(&s);
	CHECK(s.quarantine_pages == 0);
	unsigned maps_before = (unsigned)s.map_n;
	char *x = ps5wl_bigheap_alloc(PS5WL_BIGHEAP_CHUNK / 2, 0), *y = ps5wl_bigheap_alloc(PS5WL_BIGHEAP_CHUNK / 2, 0);
	CHECK(x && y);
	CHECK(ps5wl_bigheap_free(x));   /* x is quarantined; y holds the rest of the chunk */
	char *z = ps5wl_bigheap_alloc(PS5WL_BIGHEAP_CHUNK / 2, 0);   /* fits only where x was: the quarantine drains, no new chunk is mapped */
	CHECK(z == x);
	ps5wl_bigheap_stats(&s);
	CHECK((unsigned)s.map_n == maps_before && s.chunks == 1);
}
static const struct { const char *name; void (*fn)(void); } scenarios[] = {
	{ "basic", sc_basic }, { "cap-and-release", sc_cap_and_release }, { "headroom", sc_headroom },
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
