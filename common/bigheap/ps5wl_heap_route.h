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
void *ps5wl_cxx_new(size_t size);        /* a block of ours like malloc's; NULL when malloc has none */
bool ps5wl_free_owned(void *ptr);        /* frees a block of ours; false (nothing done) for any other pointer */
void *ps5wl_device_malloc(size_t size);  /* a Venus device's block (up to PS5WL_SLAB_MAX): from guest pages, else like malloc's; freed with ps5wl_free */
void ps5wl_device_heap_idle(void);       /* called every fraction of a second by one thread: guest pages of ended devices go back to Linux */

/* Supplied by the embedder (the compositor's alloc_site.c, the host tests): enable flexible memory's page heap and the slab.  Called once, by the first
 * allocation, before it is served; it must not allocate.  The guest's page heap and the devices' slab follow once there is a guest. */
void ps5wl_heap_route_start(void);
/* Supplied by the embedder too: nothing has room for a block of `size` bytes.  true: more memory came, try again; false: there is none to wait for, or the wait was long
 * enough.  *until: 0 at a request's first call, then the callee's.  It must not allocate; no lock of the heaps is held. */
bool ps5wl_heap_route_wait(size_t size, uint64_t *until);

/* What reached the SDK allocator (its one mspace mutex) and how long the calls took: only frees of blocks it made (bucket 5); buckets 0-4 (by request size: up to 2 KiB,
 * 8 KiB, 32 KiB, 64 KiB, larger) stay empty, nothing is allocated there.  ticks are TSC ticks inside __real_free, which include the wait for the mutex; slow counts the calls that
 * took more than PS5WL_ROUTE_SLOW_TICKS (about 100 us at 3.5 GHz).  cxx_declined counts operator new requests refused because both page heaps were full. */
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
