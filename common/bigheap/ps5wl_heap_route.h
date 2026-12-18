/* The process heap entry points (ps5wl_heap_route.c); exported from the compositor for the Mesa DSOs. */
#ifndef PS5WL_HEAP_ROUTE_H
#define PS5WL_HEAP_ROUTE_H

#include <stdbool.h>
#include <stddef.h>

#define PS5WL_HEAP_ROUTE_EXPORT __attribute__((visibility("default"), noinline))

void *ps5wl_malloc(size_t size);
void *ps5wl_calloc(size_t count, size_t size);
void *ps5wl_realloc(void *old, size_t size);
void ps5wl_free(void *ptr);
int ps5wl_posix_memalign(void **out, size_t alignment, size_t size);
void *ps5wl_aligned_alloc(size_t alignment, size_t size);
void *ps5wl_memalign(size_t alignment, size_t size);
size_t ps5wl_malloc_usable_size(void *ptr);
void *ps5wl_cxx_new(size_t size);        /* the slab's block of up to 2 KiB, NULL when it does not serve the request */
bool ps5wl_free_owned(void *ptr);        /* frees a slab or large-block heap block; false (nothing done) for any other pointer */

#endif
