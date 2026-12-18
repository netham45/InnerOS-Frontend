/* Large-block heap: blocks of 64 KiB and more come from backend-mapped chunks (on the console: direct memory, the pool the GPU and the guest's RAM draw
 * from) instead of the process allocator, whose memory is the console's small VM domain 0 / flexible pool.  Everything else stays with the process
 * allocator.  The aim is the Linux picture, where a Vulkan client's SPIR-V copies, pipeline caches and command buffers are ordinary memory of a process
 * of its own: here the same objects of up to ~15 concurrent Venus contexts live in the one host process, and their size class is exactly the one that
 * dominates the anonymous map (regions of 64 KiB..1 MiB; ~190 KiB each for a retained shader module).
 *
 * Contract: ps5wl_bigheap_alloc returns NULL whenever it does not serve a request (not initialised, size below the minimum or above one chunk,
 * alignment above a page, byte cap, direct-memory headroom, backend refusal, another thread already growing): the caller then asks the process
 * allocator, so the layer can only ever add capacity.  free/usable_size/owns route by ADDRESS (a pointer outside every chunk is not ours), the same
 * rule that makes the executable and the Mesa DSOs share it (deps/mesa/ps5_alloc_dso_wrap.c).  Memory of a chunk that becomes completely free is
 * given back (all but the last chunk), so a burst of contexts does not keep direct memory after it ends.
 *
 * No libc allocation, no thread-local storage, no printing; one spin lock held for a short scan of a 2048-entry run table (never across a backend
 * call).  Portable C11: the console backend is ps5wl_bigheap_ps5.c, host tests use an mmap backend. */
#ifndef PS5WL_BIGHEAP_H
#define PS5WL_BIGHEAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PS5WL_BIGHEAP_PAGE ((size_t)16384)
#define PS5WL_BIGHEAP_CHUNK ((size_t)(32u << 20))
#define PS5WL_BIGHEAP_MIN ((size_t)(64u << 10))
#define PS5WL_BIGHEAP_MAX_CHUNKS 96u

struct ps5wl_bigheap_backend {
	/* Map len bytes (a multiple of the chunk size, 2 MiB aligned), zero or not; 0 on success. `cookie` is handed back to unmap. */
	int (*map)(size_t len, void **base, uint64_t *cookie);
	void (*unmap)(void *base, size_t len, uint64_t cookie);
	/* Bytes the backend could still map right now (the console: largest free direct-memory run); the layer keeps `reserve` of it for others. */
	uint64_t (*headroom)(void);
};

struct ps5wl_bigheap_stats {
	uint64_t chunks, chunks_peak, mapped_bytes, live_bytes, live_peak, alloc_n, free_n;
	uint64_t map_n, unmap_n, map_failed;
	uint64_t fallback_cap, fallback_headroom, fallback_busy, fallback_full;   /* requests handed back to the process allocator, by reason */
	uint64_t max_bytes, reserve_bytes;
	/* Quarantine and write-after-free detection: a freed block is held back from reuse (up to 16 MiB) and carries stamp words (one per 64 KiB) that are read back
	 * when its pages are handed out again.  poison_hits counts stamps found changed; the first one is kept (address, value found, return address of the free
	 * call that released the block).  double_frees counts frees of a block that was freed and is still in the quarantine. */
	uint64_t quarantine_pages, poison_hits, poison_addr, poison_val, poison_site, double_frees;
};

/* Enable the layer; max_bytes caps the chunks mapped at once, reserve_bytes is the headroom left to the rest of the system.  Idempotent: the first call wins.
 * Returns false (layer stays off) for a missing backend or a zero cap. */
bool ps5wl_bigheap_init(const struct ps5wl_bigheap_backend *backend, uint64_t max_bytes, uint64_t reserve_bytes);

void *ps5wl_bigheap_alloc(size_t size, size_t alignment);
bool ps5wl_bigheap_owns(const void *ptr);
size_t ps5wl_bigheap_usable(const void *ptr);   /* 0 for a pointer that is not a block start of ours */
bool ps5wl_bigheap_free(void *ptr);             /* false: not ours, nothing done; the free site recorded is the caller's return address */
bool ps5wl_bigheap_free_site(void *ptr, uintptr_t site);   /* the same, with the caller's own free site (the router passes its caller's) */
void ps5wl_bigheap_flush(void);                  /* the quarantine gives every block back now (host tests; the heap also drains it when it runs out of room) */
void ps5wl_bigheap_stats(struct ps5wl_bigheap_stats *out);

/* The console backend (ps5wl_bigheap_ps5.c, direct memory of the type thread stacks and the virgl iov storage use). */
extern const struct ps5wl_bigheap_backend ps5wl_bigheap_ps5_backend;

#endif
