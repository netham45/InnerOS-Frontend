/* The process heap: blocks of up to 56 KiB come from the sharded small-object heap (ps5wl_slab.c: no global lock, the SDK allocator's one mspace mutex was what
 * the Venus compile rings slept on), blocks of 64 KiB and more from the large-block heap (direct memory on the console), everything else from the SDK allocator
 * (__real_*: GNU ld --wrap of malloc & co.; the host test supplies them).  free, realloc and usable_size route by address.  The compositor's census
 * wrappers (compositor/src/backend/ps5/alloc_site.c) and, through the dynamic exports, the Mesa DSOs (deps/mesa/ps5_alloc_dso_wrap.c) call these, so a
 * pointer may be allocated in one and freed in the other.  The slab and the large-block heap only ever add capacity: whenever one declines, the next serves. */
#include "ps5wl_heap_route.h"
#include "ps5wl_bigheap.h"
#include "ps5wl_slab.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>

void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *ptr, size_t size);
void __real_free(void *ptr);
int __real_posix_memalign(void **out, size_t alignment, size_t size);
void *__real_aligned_alloc(size_t alignment, size_t size);
void *__real_memalign(size_t alignment, size_t size);
size_t __real_malloc_usable_size(void *ptr);

static inline bool pow2(size_t v) { return v && !(v & (v - 1)); }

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

static inline void rs_note(unsigned b, uint64_t t0)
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
}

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

/* The SDK allocator call for a request of `size`, timed. */
#define SDK_TIMED(bucket, call) ({ const uint64_t t0_ = rs_now(); __typeof__(call) r_ = (call); rs_note((bucket), t0_); r_; })

PS5WL_HEAP_ROUTE_EXPORT size_t ps5wl_malloc_usable_size(void *ptr)
{
	if (!ptr)
		return 0;
	const size_t small = ps5wl_slab_usable(ptr);
	if (small)
		return small;
	return ps5wl_bigheap_owns(ptr) ? ps5wl_bigheap_usable(ptr) : __real_malloc_usable_size(ptr);
}

PS5WL_HEAP_ROUTE_EXPORT void *ps5wl_malloc(size_t size)
{
	void *ptr = ps5wl_slab_alloc(size);
	if (!ptr)
		ptr = ps5wl_bigheap_alloc(size, 0);
	return ptr ? ptr : SDK_TIMED(rs_bucket(size), __real_malloc(size));
}

PS5WL_HEAP_ROUTE_EXPORT void *ps5wl_calloc(size_t count, size_t size)
{
	size_t bytes;
	if (!__builtin_mul_overflow(count, size, &bytes)) {
		void *ptr = ps5wl_slab_alloc(bytes);
		if (!ptr)
			ptr = ps5wl_bigheap_alloc(bytes, 0);
		if (ptr)
			return memset(ptr, 0, bytes);   /* a recycled block is dirty, and fresh direct memory is not promised zero */
	}
	return SDK_TIMED(rs_bucket(count * size), __real_calloc(count, size));
}

PS5WL_HEAP_ROUTE_EXPORT void ps5wl_free(void *ptr)
{
	if (!ptr || ps5wl_slab_free(ptr) || ps5wl_bigheap_free_site(ptr, (uintptr_t)__builtin_return_address(0)))
		return;
	{
		const uint64_t t0 = rs_now();
		__real_free(ptr);
		rs_note(5, t0);
	}
}

PS5WL_HEAP_ROUTE_EXPORT void *ps5wl_realloc(void *old, size_t size)
{
	if (!old)
		return ps5wl_malloc(size);
	const size_t slab_have = ps5wl_slab_usable(old);
	if (slab_have) {   /* a small block: it stays while the new size still fits its class without wasting more than half of it */
		if (!size) {   /* what this platform's realloc(p, 0) does: free and return NULL */
			ps5wl_slab_free(old);
			return NULL;
		}
		if (size <= slab_have && size >= slab_have / 2)
			return old;
		void *ptr = ps5wl_malloc(size);
		if (!ptr)
			return NULL;
		memcpy(ptr, old, slab_have < size ? slab_have : size);
		ps5wl_slab_free(old);
		return ptr;
	}
	if (ps5wl_bigheap_owns(old)) {
		const size_t have = ps5wl_bigheap_usable(old);
		if (!size) {   /* what this platform's realloc(p, 0) does: free and return NULL */
			ps5wl_bigheap_free_site(old, (uintptr_t)__builtin_return_address(0));
			return NULL;
		}
		if (size <= have && size >= have / 2 && size >= PS5WL_BIGHEAP_MIN)
			return old;
		void *ptr = ps5wl_malloc(size);
		if (!ptr)
			return NULL;
		memcpy(ptr, old, have < size ? have : size);
		ps5wl_bigheap_free_site(old, (uintptr_t)__builtin_return_address(0));
		return ptr;
	}
	if (size >= PS5WL_BIGHEAP_MIN) {   /* a libc block that outgrows the threshold moves to the big heap; a big block moves back when it shrinks below it */
		const size_t have = __real_malloc_usable_size(old);
		if (size > have) {
			void *ptr = ps5wl_bigheap_alloc(size, 0);
			if (ptr) {
				memcpy(ptr, old, have);
				__real_free(old);
				return ptr;
			}
		}
	}
	return SDK_TIMED(rs_bucket(size), __real_realloc(old, size));
}

PS5WL_HEAP_ROUTE_EXPORT int ps5wl_posix_memalign(void **out, size_t alignment, size_t size)
{
	if (pow2(alignment) && alignment >= sizeof(void *) && alignment <= PS5WL_SLAB_ALIGN) {
		void *small = ps5wl_slab_alloc(size);
		if (small) {
			*out = small;
			return 0;
		}
	}
	if (pow2(alignment) && alignment >= sizeof(void *)) {
		void *ptr = ps5wl_bigheap_alloc(size, alignment);
		if (ptr) {
			*out = ptr;
			return 0;
		}
	}
	return SDK_TIMED(rs_bucket(size), __real_posix_memalign(out, alignment, size));
}

PS5WL_HEAP_ROUTE_EXPORT void *ps5wl_aligned_alloc(size_t alignment, size_t size)
{
	void *ptr = pow2(alignment) && alignment <= PS5WL_SLAB_ALIGN ? ps5wl_slab_alloc(size) : NULL;
	if (ptr)
		return ptr;
	ptr = pow2(alignment) ? ps5wl_bigheap_alloc(size, alignment) : NULL;
	return ptr ? ptr : SDK_TIMED(rs_bucket(size), __real_aligned_alloc(alignment, size));
}

PS5WL_HEAP_ROUTE_EXPORT void *ps5wl_memalign(size_t alignment, size_t size)
{
	void *ptr = pow2(alignment) && alignment <= PS5WL_SLAB_ALIGN ? ps5wl_slab_alloc(size) : NULL;
	if (ptr)
		return ptr;
	ptr = pow2(alignment) ? ps5wl_bigheap_alloc(size, alignment) : NULL;
	return ptr ? ptr : SDK_TIMED(rs_bucket(size), __real_memalign(alignment, size));
}

/* For the Mesa DSOs' C++ operator new / delete (deps/mesa/ps5_alloc_dso_wrap.c).  The SDK's operator new and delete live in libSceLibcInternal next to malloc and
 * serve the same mspace behind the same mutex: ACO's containers and every other `new` in the DSOs slept on it too.  ps5wl_cxx_new serves a block of up to 2 KiB from
 * the slab and returns NULL for anything else (the caller then asks the SDK's operator new, which also keeps its failure semantics: new_handler, bad_alloc);
 * ps5wl_free_owned frees a block of the slab or of the large-block heap and returns false for any other pointer (the caller then asks the SDK's operator delete,
 * which is what a block of the SDK's operator new needs). */
PS5WL_HEAP_ROUTE_EXPORT void *ps5wl_cxx_new(size_t size)
{
	void *ptr = ps5wl_slab_alloc(size);
	if (!ptr)
		atomic_fetch_add_explicit(&rs_cxx[rs_bucket(size)], 1, memory_order_relaxed);
	return ptr;
}

PS5WL_HEAP_ROUTE_EXPORT bool ps5wl_free_owned(void *ptr)
{
	return ptr && (ps5wl_slab_free(ptr) || ps5wl_bigheap_free_site(ptr, (uintptr_t)__builtin_return_address(0)));
}
