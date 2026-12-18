/* Opt-in PS5 allocation census glue (-Dalloc_site_profile=true): GNU ld --wrap routes the executable's own malloc family and mmap/munmap
 * (compositor, wlroots, libwayland, pixman, gpud, vrend: everything linked statically) here; instrumented DSOs call ps5wl_alloc_site_dso_event.
 * The bookkeeping is common/census/ps5wl_census.c (host-tested with failing mutants, conformance/census_test.py); this file only captures the
 * call site and the block's real size. libc-internal mappings (the SDK allocator's own mmaps) are NOT visible here: the census says who holds
 * the live heap bytes, and comparing their sum with the anonymous bytes of the vm_map says whether the regions are live or retained.
 *
 * Hot paths allocate nothing, take no thread-local storage (the SDK's emulated TLS allocates on first touch) and print nothing. */
#include "alloc_site.h"
#include "../../mmap_census.h"

#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/mman.h>
#include <wlr/util/log.h>

#include "../../../../common/census/ps5wl_census.h"
#include "../../../../common/census/ps5wl_heap_account.h"

#include "../../../../common/bigheap/ps5wl_bigheap.h"

#include <string.h>

/* the SDK header's prototype (const or not) is irrelevant here: bind the symbol under a private name */
extern size_t libc_usable_size(void *ptr) __asm__("malloc_usable_size");
extern const char __ehdr_start;

void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *ptr, size_t size);
void __real_free(void *ptr);
int __real_posix_memalign(void **out, size_t alignment, size_t size);
void *__real_aligned_alloc(size_t alignment, size_t size);
void *__real_memalign(size_t alignment, size_t size);
void *__real_mmap(void *address, size_t size, int prot, int flags, int fd, off_t offset);
int __real_munmap(void *address, size_t size);

/* The process heap: blocks of 64 KiB and more come from direct memory (common/bigheap), everything else from the SDK allocator; free, realloc and
 * usable_size route by address.  The Mesa DSOs reach the same functions through the exports below (deps/mesa/ps5_alloc_dso_wrap.c), so a pointer may
 * be allocated in one and freed in the other.  The big heap only ever adds capacity: whenever it declines, the SDK allocator serves the request. */
#define PS5WL_BIG_VIS __attribute__((visibility("default"), noinline))

static inline bool pow2(size_t v) { return v && !(v & (v - 1)); }

PS5WL_BIG_VIS size_t ps5wl_malloc_usable_size(void *ptr) {
	if (!ptr) return 0;
	return ps5wl_bigheap_owns(ptr) ? ps5wl_bigheap_usable(ptr) : libc_usable_size(ptr);
}
PS5WL_BIG_VIS void *ps5wl_malloc(size_t size) {
	void *ptr = ps5wl_bigheap_alloc(size, 0);
	return ptr ? ptr : __real_malloc(size);
}
PS5WL_BIG_VIS void *ps5wl_calloc(size_t count, size_t size) {
	size_t bytes;
	if (!__builtin_mul_overflow(count, size, &bytes)) {
		void *ptr = ps5wl_bigheap_alloc(bytes, 0);
		if (ptr) return memset(ptr, 0, bytes);   /* a recycled block is dirty, and fresh direct memory is not promised zero */
	}
	return __real_calloc(count, size);
}
PS5WL_BIG_VIS void ps5wl_free(void *ptr) {
	if (!ptr || ps5wl_bigheap_free(ptr)) return;
	__real_free(ptr);
}
PS5WL_BIG_VIS void *ps5wl_realloc(void *old, size_t size) {
	if (!old) return ps5wl_malloc(size);
	if (ps5wl_bigheap_owns(old)) {
		const size_t have = ps5wl_bigheap_usable(old);
		if (!size) {   /* what this platform's realloc(p, 0) does: free and return NULL */
			ps5wl_bigheap_free(old);
			return NULL;
		}
		if (size <= have && size >= have / 2 && size >= PS5WL_BIGHEAP_MIN) return old;
		void *ptr = ps5wl_malloc(size);
		if (!ptr) return NULL;
		memcpy(ptr, old, have < size ? have : size);
		ps5wl_bigheap_free(old);
		return ptr;
	}
	if (size >= PS5WL_BIGHEAP_MIN) {   /* a libc block that outgrows the threshold moves to the big heap; a big block never moves back except by shrinking */
		const size_t have = libc_usable_size(old);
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
PS5WL_BIG_VIS int ps5wl_posix_memalign(void **out, size_t alignment, size_t size) {
	if (pow2(alignment) && alignment >= sizeof(void *)) {
		void *ptr = ps5wl_bigheap_alloc(size, alignment);
		if (ptr) {
			*out = ptr;
			return 0;
		}
	}
	return __real_posix_memalign(out, alignment, size);
}
PS5WL_BIG_VIS void *ps5wl_aligned_alloc(size_t alignment, size_t size) {
	void *ptr = pow2(alignment) ? ps5wl_bigheap_alloc(size, alignment) : NULL;
	return ptr ? ptr : __real_aligned_alloc(alignment, size);
}
PS5WL_BIG_VIS void *ps5wl_memalign(size_t alignment, size_t size) {
	void *ptr = pow2(alignment) ? ps5wl_bigheap_alloc(size, alignment) : NULL;
	return ptr ? ptr : __real_memalign(alignment, size);
}

/* Large blocks from direct memory unless PS5WL_BIGHEAP_MIB=0.  The cap is what the heap may hold at once (default 1024 MiB: the flexible pool it
 * replaces is 1 GiB); PS5WL_BIGHEAP_RESERVE_MIB (default 1024) is the direct memory left to the GPU, the guest and the thread stacks. */
__attribute__((constructor)) static void bigheap_start(void) {
	const char *cap = getenv("PS5WL_BIGHEAP_MIB"), *reserve = getenv("PS5WL_BIGHEAP_RESERVE_MIB");
	const uint64_t cap_mib = cap ? strtoull(cap, NULL, 10) : 1024, reserve_mib = reserve ? strtoull(reserve, NULL, 10) : 1024;
	if (cap_mib) ps5wl_bigheap_init(&ps5wl_bigheap_ps5_backend, cap_mib << 20, reserve_mib << 20);
}

static inline void note_alloc(const void *ptr, size_t size, uintptr_t frame) {
	if (!ptr) return;
	uintptr_t pcs[PS5WL_CENSUS_DEPTH];
	ps5wl_census_walk(frame, pcs);
	const size_t usable = ps5wl_malloc_usable_size((void *)ptr);
	ps5wl_census_alloc(ptr, usable ? usable : size, pcs);
}

size_t __wrap_malloc_usable_size(void *ptr) { return ps5wl_malloc_usable_size(ptr); }
__attribute__((noinline)) void *__wrap_malloc(size_t size) {
	void *ptr = ps5wl_malloc(size);
	note_alloc(ptr, size, (uintptr_t)__builtin_frame_address(0));
	return ptr;
}
__attribute__((noinline)) void *__wrap_calloc(size_t count, size_t size) {
	void *ptr = ps5wl_calloc(count, size);
	note_alloc(ptr, count * size, (uintptr_t)__builtin_frame_address(0));
	return ptr;
}
__attribute__((noinline)) void *__wrap_realloc(void *old, size_t size) {
	void *ptr = ps5wl_realloc(old, size);
	/* A failed nonzero resize leaves old live; a zero-size NULL result consumes old on this FreeBSD allocator. */
	if (ptr || size == 0) {
		if (old) ps5wl_census_free(old);
		note_alloc(ptr, size, (uintptr_t)__builtin_frame_address(0));
	}
	return ptr;
}
__attribute__((noinline)) void __wrap_free(void *ptr) {
	if (ptr) ps5wl_census_free(ptr);
	ps5wl_free(ptr);
}
__attribute__((noinline)) int __wrap_posix_memalign(void **out, size_t alignment, size_t size) {
	int rc = ps5wl_posix_memalign(out, alignment, size);
	if (!rc) note_alloc(*out, size, (uintptr_t)__builtin_frame_address(0));
	return rc;
}
__attribute__((noinline)) void *__wrap_aligned_alloc(size_t alignment, size_t size) {
	void *ptr = ps5wl_aligned_alloc(alignment, size);
	note_alloc(ptr, size, (uintptr_t)__builtin_frame_address(0));
	return ptr;
}
__attribute__((noinline)) void *__wrap_memalign(size_t alignment, size_t size) {
	void *ptr = ps5wl_memalign(alignment, size);
	note_alloc(ptr, size, (uintptr_t)__builtin_frame_address(0));
	return ptr;
}

/* mmap_census.c (always built into the session payload) keeps the executable-made-mapping table the vmmap sampler joins with; with the census on
 * its __wrap_mmap/__wrap_munmap are compiled out (one definition) and these feed both. */
__attribute__((noinline)) void *__wrap_mmap(void *address, size_t size, int prot, int flags, int fd, off_t offset) {
	void *result = __real_mmap(address, size, prot, flags, fd, offset);
	if (result != MAP_FAILED && size) {
		if (flags & MAP_FIXED) ps5wl_census_unmap(result, size);
		if (flags & MAP_ANON) {
			uintptr_t pcs[PS5WL_CENSUS_DEPTH];
			ps5wl_census_walk((uintptr_t)__builtin_frame_address(0), pcs);
			ps5wl_census_map(result, size, pcs);
			ps5wl_mmap_census_add(result, size, (void *)pcs[0]);
		}
	}
	return result;
}
__attribute__((noinline)) int __wrap_munmap(void *address, size_t size) {
	int rc = __real_munmap(address, size);
	if (!rc && size) {
		ps5wl_census_unmap(address, size);
		ps5wl_mmap_census_remove(address, size);
	}
	return rc;
}

/* DSO wrappers call this only after a successful real operation. */
void ps5wl_alloc_site_dso_event(void *old_ptr, void *new_ptr, size_t size, uintptr_t frame, unsigned op, int flags) {
	switch (op) {
	case PS5WL_ALLOC_HEAP:
		note_alloc(new_ptr, size, frame);
		break;
	case PS5WL_REALLOC:
		if (old_ptr) ps5wl_census_free(old_ptr);
		note_alloc(new_ptr, size, frame);
		break;
	case PS5WL_FREE:
		if (old_ptr) ps5wl_census_free(old_ptr);
		break;
	case PS5WL_ANON_MMAP:
		if (new_ptr && size) {
			uintptr_t pcs[PS5WL_CENSUS_DEPTH];
			if (flags & MAP_FIXED) ps5wl_census_unmap(new_ptr, size);
			ps5wl_census_walk(frame, pcs);
			ps5wl_census_map(new_ptr, size, pcs);
		}
		break;
	case PS5WL_MUNMAP:
		if (old_ptr && size) ps5wl_census_unmap(old_ptr, size);
		break;
	}
}

void ps5wl_alloc_site_dso_module(const void *ehdr) {
	ps5wl_census_module_from_elf(ehdr, "dso");
}

static void emit(void *ctx, const char *line) {
	(void)ctx;
	wlr_log(WLR_INFO, "%s", line);
}

/* The executable is module 0 of the census: registered before main so every site and ledger row resolves to it from the first allocation. */
__attribute__((constructor)) static void register_executable(void) {
	ps5wl_census_module_from_elf(&__ehdr_start, "ps5wl");
}

void ps5wl_alloc_site_report(void) {
	/* The 15 s memory sample: the by-site census (eight sites per ranking) and the heap accounting lines (totals, owners, modules, threads, top sites). */
	ps5wl_census_report(emit, NULL, NULL, 8);
	ps5wl_heap_account_text(emit, NULL, 3);   /* the diagnostics worker may wait: include Sony libc's in-use total */
}
