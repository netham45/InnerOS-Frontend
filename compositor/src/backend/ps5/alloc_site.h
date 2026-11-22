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

/* Diagnostic-only C ABI exported from the compositor executable for
 * instrumented PS5 DSOs. old_ptr is used by realloc/free/munmap, new_ptr by
 * malloc/calloc/realloc/anonymous mmap; size is bytes, flags is mmap flags.
 * Called after a successful real operation, never on failed realloc. The SDK
 * dladdr cannot resolve custom-loaded DSOs, so caller/parent PCs must be
 * supplied by the DSO and retained without symbol lookup in the hot path. */
void ps5wl_alloc_site_dso_event(void *old_ptr, void *new_ptr, size_t size,
		uintptr_t caller, uintptr_t parent, unsigned op, int flags);

/* Called on the existing diagnostics worker every 15 seconds only when
 * -Dalloc_site_profile=true. Does not acquire a blocking allocator lock. */
void ps5wl_alloc_site_report(void);

#endif
