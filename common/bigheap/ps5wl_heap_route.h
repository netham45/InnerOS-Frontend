/* The process heap entry points (ps5wl_heap_route.c); exported from the compositor for the Mesa DSOs. */
#ifndef PS5WL_HEAP_ROUTE_H
#define PS5WL_HEAP_ROUTE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PS5WL_HEAP_ROUTE_EXPORT __attribute__((visibility("default"), noinline))

void *ps5wl_malloc(size_t size);
void *ps5wl_calloc(size_t count, size_t size);
void *ps5wl_realloc(void *old, size_t size);
void ps5wl_free(void *ptr);
int ps5wl_posix_memalign(void **out, size_t alignment, size_t size);
void *ps5wl_aligned_alloc(size_t alignment, size_t size);
void *ps5wl_memalign(size_t alignment, size_t size);
size_t ps5wl_malloc_usable_size(void *ptr);
void *ps5wl_cxx_new(size_t size);        /* the slab's block of up to 64 KiB or the large-block heap's, NULL when neither serves the request */
bool ps5wl_free_owned(void *ptr);        /* frees a slab or large-block heap block; false (nothing done) for any other pointer */

/* What reached the SDK allocator (its one mspace mutex) and how long the calls took, by request size: bucket 0 up to 2 KiB (the slab declined: cap or SDK refusal), 1 up to 8 KiB,
 * 2 up to 32 KiB, 3 up to 64 KiB, 4 larger (the large-block heap declined), 5 frees.  ticks are TSC ticks inside __real_*, which include the wait for the mutex; slow counts the calls that
 * took more than PS5WL_ROUTE_SLOW_TICKS (about 100 us at 3.5 GHz).  cxx_declined counts operator new requests the slab declined (they go to the SDK's operator new, untimed). */
#define PS5WL_ROUTE_BUCKETS 6u
#define PS5WL_ROUTE_SLOW_TICKS 350000u
struct ps5wl_route_stats {
	uint64_t calls[PS5WL_ROUTE_BUCKETS], ticks[PS5WL_ROUTE_BUCKETS], slow[PS5WL_ROUTE_BUCKETS], slow_ticks[PS5WL_ROUTE_BUCKETS], max_ticks[PS5WL_ROUTE_BUCKETS];
	uint64_t cxx_declined[PS5WL_ROUTE_BUCKETS];
};
void ps5wl_route_stats_get(struct ps5wl_route_stats *out);

/* Who spends the time in the SDK allocator: the callers that went to it, the most ticks first, by pthread_self() and by the return address into the code that called the router
 * (a module+offset the census prints).  ticks include the wait for the mutex, slow_ticks only the calls over PS5WL_ROUTE_SLOW_TICKS.  A caller whose calls are few and whose
 * max_ticks is large is a thread that kept the mutex while it did something slow (a VM call); many calls with small ticks each are the queue behind it. */
struct ps5wl_route_who { uintptr_t key; uint64_t calls, ticks, slow_ticks, max_ticks; };
unsigned ps5wl_route_who_threads(struct ps5wl_route_who *out, unsigned n);
unsigned ps5wl_route_who_sites(struct ps5wl_route_who *out, unsigned n);
uint64_t ps5wl_route_who_dropped(void);

/* The threads inside an SDK allocator call right now that have been there at least min_ticks TSC ticks, the longest first (at most n): pthread_self() key, ticks since the call began,
 * the return address into the code that called the router, the size bucket as above (5 = a free).  An empty list while the compile rings sleep at the mutex's wait path means the
 * mutex is held by a thread outside the router (libc's own allocations: stdio, thread creation, TLS). */
struct ps5wl_route_inflight { uintptr_t key; uint64_t age_ticks, site; uint32_t bucket; };
unsigned ps5wl_route_inflight(struct ps5wl_route_inflight *out, unsigned n, uint64_t min_ticks);
#endif
