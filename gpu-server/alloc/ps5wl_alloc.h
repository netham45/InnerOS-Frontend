/* ps5wl process allocator layer: mimalloc over ONE pre-reserved arena.
 *
 * Default-off, executable-only. The payload links it with GNU ld
 * --wrap=malloc,calloc,realloc,free,memalign,posix_memalign,aligned_alloc,
 * malloc_usable_size (ps5wl_alloc_wrap.c maps each __wrap_X to ps5wl_X), so the
 * hot paths of the payload do not depend on the SDK allocator (jemalloc inside
 * libSceLibcInternal), whose lock a thread can hold across a kernel wait.
 *
 *   - Requests of at most PS5WL_ALLOC_MAX_SERVED bytes (alignment at most
 *     PS5WL_ALLOC_MAX_ALIGN) come from the arena. It is reserved once, with
 *     mimalloc forbidden to take any other OS memory (limit_os_alloc, no extra
 *     arena reservation) and to purge/decommit, so a warmed process makes no
 *     mmap/munmap/madvise for allocation. Per-thread mimalloc metadata (one
 *     page per thread) is the only OS memory mimalloc still maps, at thread
 *     start, never on a malloc or free.
 *   - Larger requests and arena exhaustion go to the real libc allocator
 *     (__real_malloc & co. through --wrap).
 *   - free/realloc/malloc_usable_size route by ADDRESS: a pointer outside the
 *     arena belongs to libc (the process also receives libc/DSO pointers).
 *   - The first call lazy-initialises without calling malloc (the allocator is
 *     used before main). While another thread (or a recursive call from inside
 *     initialisation) is initialising, requests are served by the libc
 *     allocator; they stay correct because routing is by address.
 *
 * A pointer returned here MUST be freed by a caller bound to this layer. A
 * shared object that is not --wrap'd would pass it to the libc free; see
 * gpu-server/DESIGN.md "Process allocator layer".
 */
#ifndef PS5WL_ALLOC_H
#define PS5WL_ALLOC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Default virtual arena size, demand-committed; override with -DPS5WL_ALLOC_ARENA_MIB=n
 * or ps5wl_alloc_configure() before the first allocation. mimalloc hands the arena
 * out in 32 MiB blocks and every allocating thread owns at least one block, so
 * the arena must cover (threads + live large objects) * 32 MiB. */
#ifndef PS5WL_ALLOC_ARENA_MIB
#define PS5WL_ALLOC_ARENA_MIB 1024u
#endif
/* Largest request served by the arena (mimalloc's largest non-huge page is 16 MiB). */
#define PS5WL_ALLOC_MAX_SERVED ((size_t)8 << 20)
/* Largest alignment served by the arena; stricter requests go to libc. */
#define PS5WL_ALLOC_MAX_ALIGN ((size_t)1 << 20)

/* Cold-path counters (relaxed atomics; the hot path counts nothing). */
struct ps5wl_alloc_stats {
	int           state;               /* 0 uninitialised, 1 initialising, 2 ready, 3 disabled (init failed) */
	size_t        arena_bytes;         /* reserved virtual size, 0 until ready */
	uintptr_t     arena_base;          /* its address (never in RADV's PS5 window or region; see ps5wl_alloc.c), 0 until ready */
	unsigned long fallback_size;       /* request over the served limits -> libc */
	unsigned long fallback_exhausted;  /* arena could not serve -> libc */
	unsigned long fallback_init;       /* served by libc while not ready */
	unsigned long misrouted;           /* mimalloc returned a non-arena pointer (must stay 0) */
};

/* Set the arena size (rounded up to whole 32 MiB blocks). 0 on success, -1 once
 * the allocator has started initialising or for bytes == 0. */
int ps5wl_alloc_configure(size_t arena_bytes);
/* 1 when p lies in the arena (i.e. was returned by this layer's arena). */
int ps5wl_alloc_owns(const void *p);
void ps5wl_alloc_get_stats(struct ps5wl_alloc_stats *out);
/* Cold path (the census tick): mimalloc's own memory statistics, one call of emit per line of its stats report whose label is reserved,
 * committed (current = arena bytes made accessible; mimalloc never decommits here), touched, segments, arenas, mmaps or commits (commit
 * calls = mprotect of arena ranges), blanks squeezed. Nothing before the arena is ready. */
void ps5wl_alloc_mi_stats(void (*emit)(const char *line, void *arg), void *arg);

void *ps5wl_malloc(size_t size);
void *ps5wl_calloc(size_t count, size_t size);
void *ps5wl_realloc(void *ptr, size_t size);
void ps5wl_free(void *ptr);
void *ps5wl_memalign(size_t alignment, size_t size);
int ps5wl_posix_memalign(void **out, size_t alignment, size_t size);
void *ps5wl_aligned_alloc(size_t alignment, size_t size);
size_t ps5wl_malloc_usable_size(void *ptr);

#ifdef __cplusplus
}
#endif
#endif
