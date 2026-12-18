#ifndef PS5WL_ALLOC_SITE_H
#define PS5WL_ALLOC_SITE_H

#include <stddef.h>
#include <stdint.h>

enum ps5wl_alloc_site_op {
	PS5WL_ALLOC_HEAP = 0,
	PS5WL_REALLOC = 1,
	PS5WL_FREE = 2,
	PS5WL_ANON_MMAP = 3,
	PS5WL_MUNMAP = 4,
};

/* Allocation census (common/census/ps5wl_census.c): the executable's own malloc family and mmap calls are routed here by GNU ld --wrap, the
 * instrumented Mesa/RADV/Zink DSOs (deps/mesa/ps5_alloc_dso_wrap.c, built by deps/mesa/build.py; PS5WL_HEAP_ACCOUNTING=0 leaves them out) call the two
 * functions below, which the executable exports in its .dynsym. On by default (-Dalloc_census); the DSO event hooks are weak, so a payload without them still loads.
 *
 * ps5wl_alloc_site_dso_event: called by a DSO wrapper AFTER the real operation succeeded. old_ptr is used by realloc/free/munmap, new_ptr by
 * malloc/calloc/realloc/memalign/anonymous mmap; size is the requested bytes (mmap: the length), flags the mmap flags. `frame` is the wrapper's own
 * __builtin_frame_address(0): the executable walks the frame-pointer chain from it (frame[1] = return address into the allocating function,
 * then its callers), so a DSO built with -fno-omit-frame-pointer yields three call-site PCs per event with nothing but a pointer passed.
 * The block's real size is read here with malloc_usable_size. Nothing is allocated or printed.
 *
 * ps5wl_alloc_site_dso_module: called once from a DSO constructor with &__ehdr_start; registers [base, end) and the DT_SONAME so the
 * report prints module+offset (resolve offline with addr2line against the same DSO file; the SDK dladdr cannot see custom-loaded DSOs). */
void ps5wl_alloc_site_dso_event(void *old_ptr, void *new_ptr, size_t size, uintptr_t frame, unsigned op, int flags);
void ps5wl_alloc_site_dso_module(const void *ehdr);

/* Called on the existing diagnostics worker every 15 seconds only when -Dalloc_site_profile=true: the census report (totals, size classes, top
 * sites by live bytes / growth / alloc churn, with module+offset call sites). Never blocks: a concurrent report returns at once. */
void ps5wl_alloc_site_report(void);

#endif
