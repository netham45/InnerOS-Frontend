/* The process heap: blocks of up to 64 KiB come from the sharded small-object heap (ps5wl_slab.c: no global lock), everything else and whatever the slab declines
 * from the page heaps (ps5wl_bigheap.h: flexible memory, then guest pages).  Nothing is ever allocated through the SDK allocator, whose pages are wired
 * from the console's small VM domain 0: when both page heaps are full the request fails (NULL, ENOMEM).  Pointers the SDK allocator made anyway (libc's own
 * allocations, freed by our callers) are recognised by address and handed back to it.  The heaps are started by ps5wl_heap_route_start() on the first call,
 * whichever comes first: the executable's census wrappers (compositor/src/backend/ps5/alloc_site.c) or, through the dynamic exports, the Mesa DSOs
 * (deps/mesa/ps5_alloc_dso_wrap.c), so a pointer may be allocated in one and freed in the other. */
#include "ps5wl_heap_route.h"
#include "ps5wl_bigheap.h"
#include "ps5wl_slab.h"

#include <errno.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>

/* 0 (the release build profile): the calls into the SDK allocator are not timed. */
#ifndef PS5WL_ALLOC_CENSUS
#define PS5WL_ALLOC_CENSUS 1
#endif

void __real_free(void *ptr);
size_t __real_malloc_usable_size(void *ptr);

static inline bool pow2(size_t v) { return v && !(v & (v - 1)); }

#if PS5WL_ALLOC_CENSUS
/* Time spent in the SDK allocator, by request size (see ps5wl_heap_route.h).  The calls are serialised by the SDK's mutex, so a few relaxed atomics beside them cost nothing
 * the lock does not already; the ticks include the wait for it. */
static _Atomic uint64_t rs_calls[PS5WL_ROUTE_BUCKETS], rs_ticks[PS5WL_ROUTE_BUCKETS], rs_slow[PS5WL_ROUTE_BUCKETS], rs_slow_ticks[PS5WL_ROUTE_BUCKETS], rs_max[PS5WL_ROUTE_BUCKETS],
	rs_cxx[PS5WL_ROUTE_BUCKETS];

static inline uint64_t rs_now(void)
{
#if defined(__x86_64__) || defined(__i386__)
	return __builtin_ia32_rdtsc();
#else
	return 0;
#endif
}

static inline unsigned rs_bucket(size_t size)
{
	return size <= 2048 ? 0 : size <= 8192 ? 1 : size <= 32768 ? 2 : size <= 65536 ? 3 : 4;
}

/* Who calls the SDK allocator and how long they stay in it: two small open-addressing tables, one keyed by the caller's pthread_self() (the key the census thread rows use,
 * so the report can name the thread's role and owner) and one by the caller's return address, filled by a compare-and-swap on the key (no lock, no allocation, no
 * thread-local storage).  A full table drops the sample (rs_who_dropped). */
#define WHO_SLOTS 128u
struct who_slot { _Atomic uintptr_t key; _Atomic uint64_t calls, ticks, slow_ticks, max_ticks; };
static struct who_slot who_thread[WHO_SLOTS], who_site[WHO_SLOTS];
static _Atomic uint64_t rs_who_dropped;

static inline uintptr_t who_tid(void) { return (uintptr_t)pthread_self(); }

static void who_note(struct who_slot *table, uintptr_t key, uint64_t d)
{
	if (!key)
		return;
	uint64_t h = (uint64_t)key * UINT64_C(0x9E3779B97F4A7C15);
	for (unsigned probe = 0; probe < WHO_SLOTS; probe++) {
		struct who_slot *s = &table[((unsigned)(h >> 40) + probe) & (WHO_SLOTS - 1u)];
		uintptr_t have = atomic_load_explicit(&s->key, memory_order_relaxed);
		if (!have && atomic_compare_exchange_strong_explicit(&s->key, &have, key, memory_order_relaxed, memory_order_relaxed))
			have = key;
		if (have == key) {
			atomic_fetch_add_explicit(&s->calls, 1, memory_order_relaxed);
			atomic_fetch_add_explicit(&s->ticks, d, memory_order_relaxed);
			if (d > PS5WL_ROUTE_SLOW_TICKS)
				atomic_fetch_add_explicit(&s->slow_ticks, d, memory_order_relaxed);
			uint64_t m = atomic_load_explicit(&s->max_ticks, memory_order_relaxed);
			while (d > m && !atomic_compare_exchange_weak_explicit(&s->max_ticks, &m, d, memory_order_relaxed, memory_order_relaxed))
				;
			return;
		}
	}
	atomic_fetch_add_explicit(&rs_who_dropped, 1, memory_order_relaxed);
}

static inline void rs_note(unsigned b, uint64_t t0, uintptr_t site)
{
	const uint64_t d = rs_now() - t0;
	atomic_fetch_add_explicit(&rs_calls[b], 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&rs_ticks[b], d, memory_order_relaxed);
	if (d > PS5WL_ROUTE_SLOW_TICKS) {
		atomic_fetch_add_explicit(&rs_slow[b], 1, memory_order_relaxed);
		atomic_fetch_add_explicit(&rs_slow_ticks[b], d, memory_order_relaxed);
	}
	uint64_t m = atomic_load_explicit(&rs_max[b], memory_order_relaxed);
	while (d > m && !atomic_compare_exchange_weak_explicit(&rs_max[b], &m, d, memory_order_relaxed, memory_order_relaxed))
		;
	who_note(who_thread, who_tid(), d);
	who_note(who_site, site, d);
}

static int who_cmp(const void *a, const void *b)
{
	const struct ps5wl_route_who *x = a, *y = b;
	return x->ticks < y->ticks ? 1 : x->ticks > y->ticks ? -1 : 0;
}

static unsigned who_top(struct who_slot *table, struct ps5wl_route_who *out, unsigned n)
{
	struct ps5wl_route_who all[WHO_SLOTS];
	unsigned have = 0;
	for (unsigned i = 0; i < WHO_SLOTS; i++) {
		const uintptr_t key = atomic_load_explicit(&table[i].key, memory_order_relaxed);
		if (!key)
			continue;
		all[have++] = (struct ps5wl_route_who){ key, atomic_load(&table[i].calls), atomic_load(&table[i].ticks), atomic_load(&table[i].slow_ticks), atomic_load(&table[i].max_ticks) };
	}
	qsort(all, have, sizeof(all[0]), who_cmp);
	if (have > n)
		have = n;
	memcpy(out, all, have * sizeof(all[0]));
	return have;
}

unsigned ps5wl_route_who_threads(struct ps5wl_route_who *out, unsigned n) { return who_top(who_thread, out, n); }
unsigned ps5wl_route_who_sites(struct ps5wl_route_who *out, unsigned n) { return who_top(who_site, out, n); }
uint64_t ps5wl_route_who_dropped(void) { return atomic_load(&rs_who_dropped); }

void ps5wl_route_stats_get(struct ps5wl_route_stats *out)
{
	for (unsigned i = 0; i < PS5WL_ROUTE_BUCKETS; i++) {
		out->calls[i] = atomic_load(&rs_calls[i]);
		out->ticks[i] = atomic_load(&rs_ticks[i]);
		out->slow[i] = atomic_load(&rs_slow[i]);
		out->slow_ticks[i] = atomic_load(&rs_slow_ticks[i]);
		out->max_ticks[i] = atomic_load(&rs_max[i]);
		out->cxx_declined[i] = atomic_load(&rs_cxx[i]);
	}
}

/* Who is inside an SDK allocator call right now (entered, not yet returned), and since when: the holder of the mspace mutex is one of them, and a holder that sleeps for
 * seconds in the kernel inside it (the pf222 stall: every compile ring at the mutex's wait path, minutes) is the one that has been there longest.  A slot per thread in flight
 * (claimed by compare-and-swap on the pthread_self() key, cleared on return); a full table loses the sample. */
#define IF_SLOTS 128u
struct inflight_slot { _Atomic uintptr_t key; _Atomic uint64_t t0, site; _Atomic uint32_t bucket; };
static struct inflight_slot inflight[IF_SLOTS];

static inline int if_enter(unsigned bucket, uint64_t t0, uintptr_t site)
{
	const uintptr_t key = (uintptr_t)pthread_self();
	uint64_t h = (uint64_t)key * UINT64_C(0x9E3779B97F4A7C15);
	for (unsigned probe = 0; probe < 8; probe++) {
		const unsigned i = ((unsigned)(h >> 40) + probe) & (IF_SLOTS - 1u);
		uintptr_t none = 0;
		if (atomic_compare_exchange_strong_explicit(&inflight[i].key, &none, key, memory_order_acquire, memory_order_relaxed)) {
			atomic_store_explicit(&inflight[i].t0, t0, memory_order_relaxed);
			atomic_store_explicit(&inflight[i].site, site, memory_order_relaxed);
			atomic_store_explicit(&inflight[i].bucket, bucket, memory_order_relaxed);
			return (int)i;
		}
	}
	return -1;
}

static inline void if_leave(int i)
{
	if (i >= 0)
		atomic_store_explicit(&inflight[i].key, 0, memory_order_release);
}

unsigned ps5wl_route_inflight(struct ps5wl_route_inflight *out, unsigned n, uint64_t min_ticks)
{
	const uint64_t now = rs_now();
	unsigned have = 0;
	for (unsigned i = 0; i < IF_SLOTS; i++) {
		const uintptr_t key = atomic_load_explicit(&inflight[i].key, memory_order_acquire);
		if (!key)
			continue;
		const uint64_t t0 = atomic_load_explicit(&inflight[i].t0, memory_order_relaxed);
		const uint64_t site = atomic_load_explicit(&inflight[i].site, memory_order_relaxed);
		const uint32_t bucket = atomic_load_explicit(&inflight[i].bucket, memory_order_relaxed);
		if (atomic_load_explicit(&inflight[i].key, memory_order_acquire) != key || now < t0 || now - t0 < min_ticks)
			continue;
		unsigned at = have < n ? have : n;   /* keep the n oldest: insertion, oldest first */
		if (have >= n && out[n - 1].age_ticks >= now - t0)
			continue;
		if (have < n)
			have++;
		else
			at = n - 1;
		while (at > 0 && out[at - 1].age_ticks < now - t0) {
			out[at] = out[at - 1];
			at--;
		}
		out[at] = (struct ps5wl_route_inflight){ key, now - t0, site, bucket };
	}
	return have;
}
#endif


/* 0 not started, 1 starting, 2 started. */
static atomic_int route_state;

static void route_begin(void)
{
	int expected = 0;
	if (atomic_compare_exchange_strong_explicit(&route_state, &expected, 1, memory_order_acquire, memory_order_relaxed)) {
		ps5wl_heap_route_start();
		atomic_store_explicit(&route_state, 2, memory_order_release);
		return;
	}
	while (atomic_load_explicit(&route_state, memory_order_acquire) != 2)
		sched_yield();
}

static inline void route_ready(void)
{
	if (atomic_load_explicit(&route_state, memory_order_acquire) != 2)
		route_begin();
}

/* Whole pages: flexible memory, then guest pages. */
static void *page_alloc(size_t size, size_t alignment)
{
	void *ptr = ps5wl_bigheap_alloc(ps5wl_bigheap_flexible, size, alignment);
	return ptr ? ptr : ps5wl_bigheap_alloc(ps5wl_bigheap_guest, size, alignment);
}

static struct ps5wl_bigheap *page_owner(const void *ptr)
{
	return ps5wl_bigheap_owns(ps5wl_bigheap_flexible, ptr) ? ps5wl_bigheap_flexible :
		ps5wl_bigheap_owns(ps5wl_bigheap_guest, ptr) ? ps5wl_bigheap_guest :
		ps5wl_bigheap_owns(ps5wl_bigheap_device, ptr) ? ps5wl_bigheap_device : NULL;
}

static inline void *try_alloc(size_t size)
{
	void *ptr = ps5wl_slab_alloc(size);
	return ptr ? ptr : page_alloc(size ? size : 1, 0);
}

static inline void *try_aligned(size_t alignment, size_t size)
{
	void *ptr = alignment <= PS5WL_SLAB_ALIGN_MAX ? ps5wl_slab_alloc_aligned(size, alignment) : NULL;
	return ptr ? ptr : page_alloc(size ? size : 1, alignment);
}

/* Nothing has room (alignment 0: malloc's).  Most callers, the shader compiler first, do not survive a NULL: while more memory can come, the request waits for
 * it.  Apart from the paths above, which it would make slower. */
static __attribute__((noinline, cold)) void *wait_alloc(size_t alignment, size_t size)
{
	uint64_t until = 0;
	void *ptr = NULL;
	while (!ptr && size <= PS5WL_BIGHEAP_GUEST_MAX_BLOCK && ps5wl_heap_route_wait(size, &until)) {
		ps5wl_bigheap_retry(ps5wl_bigheap_flexible);
		ptr = alignment ? try_aligned(alignment, size) : try_alloc(size);
	}
	if (!ptr)
		errno = ENOMEM;
	return ptr;
}

static void *block_alloc(size_t size)
{
	void *ptr = try_alloc(size);
	return __builtin_expect(ptr != NULL, 1) ? ptr : wait_alloc(0, size);
}

/* A block of ours freed; false for a pointer that is not ours. */
static bool owned_free(void *ptr, uintptr_t site)
{
	if (ps5wl_slab_free(ptr))
		return true;
	struct ps5wl_bigheap *heap = page_owner(ptr);
	return heap && ps5wl_bigheap_free_site(heap, ptr, site);
}

/* A pointer the SDK allocator made (libc's own allocations), handed back to it. */
static void foreign_free(void *ptr)
{
#if PS5WL_ALLOC_CENSUS
	const uint64_t t0 = rs_now();
	const uintptr_t site = (uintptr_t)__builtin_return_address(0);
	const int slot = if_enter(5, t0, site);
	__real_free(ptr);
	if_leave(slot);
	rs_note(5, t0, site);
#else
	__real_free(ptr);
#endif
}

static void *aligned_block(size_t alignment, size_t size)
{
	if (!pow2(alignment) || alignment > PS5WL_BIGHEAP_UNIT) {
		errno = pow2(alignment) ? ENOMEM : EINVAL;
		return NULL;
	}
	void *ptr = try_aligned(alignment, size);
	return ptr ? ptr : wait_alloc(alignment, size);
}

PS5WL_HEAP_ROUTE_EXPORT size_t ps5wl_malloc_usable_size(void *ptr)
{
	if (!ptr)
		return 0;
	const size_t small = ps5wl_slab_usable(ptr);
	if (small)
		return small;
	const struct ps5wl_bigheap *heap = page_owner(ptr);
	return heap ? ps5wl_bigheap_usable(heap, ptr) : __real_malloc_usable_size(ptr);
}

PS5WL_HEAP_ROUTE_EXPORT void *ps5wl_malloc(size_t size)
{
	route_ready();
	return block_alloc(size);
}

PS5WL_HEAP_ROUTE_EXPORT void *ps5wl_calloc(size_t count, size_t size)
{
	size_t bytes;
	route_ready();
	if (__builtin_mul_overflow(count, size, &bytes)) {
		errno = ENOMEM;
		return NULL;
	}
	void *ptr = block_alloc(bytes);
	return ptr ? memset(ptr, 0, bytes) : NULL;   /* a recycled block is dirty, and fresh memory is not promised zero */
}

PS5WL_HEAP_ROUTE_EXPORT void ps5wl_free(void *ptr)
{
	if (ptr && !owned_free(ptr, (uintptr_t)__builtin_return_address(0)))
		foreign_free(ptr);
}

PS5WL_HEAP_ROUTE_EXPORT void *ps5wl_realloc(void *old, size_t size)
{
	if (!old)
		return ps5wl_malloc(size);
	route_ready();
	const uintptr_t site = (uintptr_t)__builtin_return_address(0);
	size_t have = ps5wl_slab_usable(old);
	const struct ps5wl_bigheap *heap = have ? NULL : page_owner(old);
	if (heap)
		have = ps5wl_bigheap_usable(heap, old);
	const bool ours = ps5wl_slab_usable(old) || heap;
	if (!ours)
		have = __real_malloc_usable_size(old);
	if (!size) {   /* what this platform's realloc(p, 0) does: free and return NULL */
		if (!ours || !owned_free(old, site))
			foreign_free(old);
		return NULL;
	}
	/* a block of ours stays while the new size still fits it without wasting more than half of it */
	if (ours && size <= have && size >= have / 2 && (heap ? size >= PS5WL_BIGHEAP_MIN : true))
		return old;
	void *ptr = block_alloc(size);
	if (!ptr)
		return NULL;
	memcpy(ptr, old, have < size ? have : size);
	if (!ours || !owned_free(old, site))
		foreign_free(old);
	return ptr;
}

PS5WL_HEAP_ROUTE_EXPORT int ps5wl_posix_memalign(void **out, size_t alignment, size_t size)
{
	route_ready();
	if (!pow2(alignment) || alignment < sizeof(void *))
		return EINVAL;
	void *ptr = aligned_block(alignment, size);
	if (!ptr)
		return ENOMEM;
	*out = ptr;
	return 0;
}

PS5WL_HEAP_ROUTE_EXPORT void *ps5wl_aligned_alloc(size_t alignment, size_t size)
{
	route_ready();
	return aligned_block(alignment, size);
}

PS5WL_HEAP_ROUTE_EXPORT void *ps5wl_memalign(size_t alignment, size_t size)
{
	route_ready();
	return aligned_block(alignment, size);
}

void *ps5wl_device_malloc(size_t size)
{
	void *ptr = ps5wl_slab_device_alloc(size);
	return ptr ? ptr : ps5wl_malloc(size);
}

void ps5wl_device_heap_idle(void)
{
	if (ps5wl_bigheap_enabled(ps5wl_bigheap_device) && ps5wl_slab_device_idle())
		ps5wl_bigheap_flush(ps5wl_bigheap_device);
}

/* For the Mesa DSOs' C++ operator new / delete (deps/mesa/ps5_alloc_dso_wrap.c): the same heaps as malloc.  ps5wl_cxx_new returns NULL when malloc
 * does; ps5wl_free_owned frees a block of ours and returns false for any other pointer (the caller then asks the SDK's operator delete, which is what a
 * block of the SDK's operator new needs). */
PS5WL_HEAP_ROUTE_EXPORT void *ps5wl_cxx_new(size_t size)
{
	route_ready();
	void *ptr = block_alloc(size);
#if PS5WL_ALLOC_CENSUS
	if (!ptr)
		atomic_fetch_add_explicit(&rs_cxx[rs_bucket(size)], 1, memory_order_relaxed);
#endif
	return ptr;
}

PS5WL_HEAP_ROUTE_EXPORT bool ps5wl_free_owned(void *ptr)
{
	return ptr && owned_free(ptr, (uintptr_t)__builtin_return_address(0));
}
