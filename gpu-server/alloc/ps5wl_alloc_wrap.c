/* GNU ld --wrap entry points: every reference to the libc allocator in the
 * final executable is redirected here. Link with
 *   -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=free,--wrap=memalign,
 *   --wrap=posix_memalign,--wrap=aligned_alloc,--wrap=malloc_usable_size
 * References inside shared objects and inside libc itself are NOT redirected. */
#include "ps5wl_alloc.h"

void *__wrap_malloc(size_t size) { return ps5wl_malloc(size); }
void *__wrap_calloc(size_t count, size_t size) { return ps5wl_calloc(count, size); }
void *__wrap_realloc(void *ptr, size_t size) { return ps5wl_realloc(ptr, size); }
void __wrap_free(void *ptr) { ps5wl_free(ptr); }
void *__wrap_memalign(size_t alignment, size_t size) { return ps5wl_memalign(alignment, size); }
int __wrap_posix_memalign(void **out, size_t alignment, size_t size) {
	return ps5wl_posix_memalign(out, alignment, size);
}
void *__wrap_aligned_alloc(size_t alignment, size_t size) { return ps5wl_aligned_alloc(alignment, size); }
size_t __wrap_malloc_usable_size(void *ptr) { return ps5wl_malloc_usable_size(ptr); }
