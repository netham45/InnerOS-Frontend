/* The process heap: blocks of up to 2 KiB come from the sharded small-object heap (ps5wl_slab.c: no global lock, the SDK allocator's one mspace mutex was what
 * the Venus compile rings slept on), blocks of 64 KiB and more from the large-block heap (direct memory on the console), everything else from the SDK allocator
 * (__real_*: GNU ld --wrap of malloc & co.; the host test supplies them).  free, realloc and usable_size route by address.  The compositor's census
 * wrappers (compositor/src/backend/ps5/alloc_site.c) and, through the dynamic exports, the Mesa DSOs (deps/mesa/ps5_alloc_dso_wrap.c) call these, so a
 * pointer may be allocated in one and freed in the other.  The slab and the large-block heap only ever add capacity: whenever one declines, the next serves. */
#include "ps5wl_heap_route.h"
#include "ps5wl_bigheap.h"
#include "ps5wl_slab.h"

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
	return ptr ? ptr : __real_malloc(size);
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
	return __real_calloc(count, size);
}

PS5WL_HEAP_ROUTE_EXPORT void ps5wl_free(void *ptr)
{
	if (!ptr || ps5wl_slab_free(ptr) || ps5wl_bigheap_free_site(ptr, (uintptr_t)__builtin_return_address(0)))
		return;
	__real_free(ptr);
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
	return __real_realloc(old, size);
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
	return __real_posix_memalign(out, alignment, size);
}

PS5WL_HEAP_ROUTE_EXPORT void *ps5wl_aligned_alloc(size_t alignment, size_t size)
{
	void *ptr = pow2(alignment) && alignment <= PS5WL_SLAB_ALIGN ? ps5wl_slab_alloc(size) : NULL;
	if (ptr)
		return ptr;
	ptr = pow2(alignment) ? ps5wl_bigheap_alloc(size, alignment) : NULL;
	return ptr ? ptr : __real_aligned_alloc(alignment, size);
}

PS5WL_HEAP_ROUTE_EXPORT void *ps5wl_memalign(size_t alignment, size_t size)
{
	void *ptr = pow2(alignment) && alignment <= PS5WL_SLAB_ALIGN ? ps5wl_slab_alloc(size) : NULL;
	if (ptr)
		return ptr;
	ptr = pow2(alignment) ? ps5wl_bigheap_alloc(size, alignment) : NULL;
	return ptr ? ptr : __real_memalign(alignment, size);
}

/* For the Mesa DSOs' C++ operator new / delete (deps/mesa/ps5_alloc_dso_wrap.c).  The SDK's operator new and delete live in libSceLibcInternal next to malloc and
 * serve the same mspace behind the same mutex: ACO's containers and every other `new` in the DSOs slept on it too.  ps5wl_cxx_new serves a block of up to 2 KiB from
 * the slab and returns NULL for anything else (the caller then asks the SDK's operator new, which also keeps its failure semantics: new_handler, bad_alloc);
 * ps5wl_free_owned frees a block of the slab or of the large-block heap and returns false for any other pointer (the caller then asks the SDK's operator delete,
 * which is what a block of the SDK's operator new needs). */
PS5WL_HEAP_ROUTE_EXPORT void *ps5wl_cxx_new(size_t size)
{
	return ps5wl_slab_alloc(size);
}

PS5WL_HEAP_ROUTE_EXPORT bool ps5wl_free_owned(void *ptr)
{
	return ptr && (ps5wl_slab_free(ptr) || ps5wl_bigheap_free_site(ptr, (uintptr_t)__builtin_return_address(0)));
}
