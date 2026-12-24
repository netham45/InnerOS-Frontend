/* Page heaps over fixed budgets of explicitly mapped memory, so that the process heap never grows through the SDK allocator (whose pages are wired from the
 * console's small VM domain 0).  Two instances:
 *  - ps5wl_bigheap_direct: blocks of 64 KiB and more, from the GPU server's direct-memory budget (the host's fixed part of the direct pool,
 *    compositor/src/runtime.h);
 *  - ps5wl_bigheap_flexible: the small-object heap's spans (ps5wl_slab.c) and whatever the direct budget cannot hold, from the title's flexible memory.
 * The router (ps5wl_heap_route.c) asks them in that order; when both are full the request fails.  The aim is the Linux picture, where a Vulkan client's SPIR-V
 * copies, pipeline caches and command buffers are ordinary memory of a process of its own: here the same objects of up to ~15 concurrent Venus contexts live
 * in the one host process.
 *
 * A heap is one address range reserved at init; memory is committed into it in 2 MiB units up to the heap's budget.  Until the budget is held
 * (ps5wl_bigheap_hold) a unit that becomes free goes back, beyond a small slack, so a burst does not keep memory after it ends and a mostly empty heap does not
 * hold whole large chunks.  Nothing depends on how much free memory the rest of the system has right now: the budget is the host's own.
 *
 * Contract: ps5wl_bigheap_alloc returns NULL whenever it does not serve a request (not initialised, size zero or above the largest block, alignment above a
 * unit, budget full, backend refusal).  A request that finds another thread committing units waits for it and tries again.  owns/usable/free route by ADDRESS (a pointer outside the range is not ours), the
 * same rule that makes the executable and the Mesa DSOs share them (deps/mesa/ps5_alloc_dso_wrap.c).
 *
 * No libc allocation, no thread-local storage, no printing; one spin lock per heap held for a short scan of the run table (never across a backend call).
 * Portable C11: the console backends are ps5wl_bigheap_ps5.c, host tests use an mmap backend. */
#ifndef PS5WL_BIGHEAP_H
#define PS5WL_BIGHEAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PS5WL_BIGHEAP_PAGE ((size_t)16384)
#define PS5WL_BIGHEAP_UNIT ((size_t)(2u << 20))            /* memory is committed and returned in units of this size; the largest alignment served */
#define PS5WL_BIGHEAP_MIN ((size_t)(64u << 10))             /* the router's threshold: smaller blocks are the slab's */
#define PS5WL_BIGHEAP_MAX_BLOCK ((size_t)(32u << 20))       /* larger blocks are refused */
#define PS5WL_BIGHEAP_MAX_RANGE ((uint64_t)2 << 30)         /* bound of a heap's address range (and of the static run tables) */

struct ps5wl_bigheap_backend {
	/* Reserve len bytes of address space (a multiple of the unit, unit aligned) with no memory behind it; 0 on success. */
	int (*reserve)(size_t len, void **base);
	/* Put memory (zero or not) behind [at, at + len), one unit inside the reservation; 0 on success.  `cookie` is handed back to decommit. */
	int (*commit)(void *at, size_t len, uint64_t *cookie);
	/* Give that memory back, leaving [at, at + len) reserved; 0 on success.  On failure the memory stays where it was and the heap keeps it. */
	int (*decommit)(void *at, size_t len, uint64_t cookie);
};

struct ps5wl_bigheap_stats {
	uint64_t units, units_peak, mapped_bytes, live_bytes, live_peak, alloc_n, free_n;
	uint64_t map_n, unmap_n, map_failed, unmap_failed;
	uint64_t fallback_cap, fallback_map, fallback_busy, fallback_full;   /* requests not served, by reason (busy: waited for another thread's commit, then tried again) */
	uint64_t budget_bytes;
	/* Quarantine and write-after-free detection: a freed block is held back from reuse (up to 16 MiB) and carries stamp words (one per 64 KiB) that are read back
	 * when its pages are handed out again.  poison_hits counts stamps found changed; the first one is kept (address, value found, return address of the free
	 * call that released the block).  double_frees counts frees of a block that was freed and is still in the quarantine. */
	uint64_t quarantine_pages, poison_hits, poison_addr, poison_val, poison_site, double_frees;
};

struct ps5wl_bigheap;
extern struct ps5wl_bigheap *const ps5wl_bigheap_direct;
extern struct ps5wl_bigheap *const ps5wl_bigheap_flexible;

/* Enable a heap: reserves an address range of range_bytes (whole units, at most PS5WL_BIGHEAP_MAX_RANGE), commits nothing; at most budget_bytes are committed at
 * once.  Idempotent: the first successful call wins.  Returns false (the heap stays off) for a missing backend, a range under one unit or a refused reservation. */
bool ps5wl_bigheap_init(struct ps5wl_bigheap *heap, const struct ps5wl_bigheap_backend *backend, uint64_t range_bytes, uint64_t budget_bytes);
/* Hold a budget of budget_bytes (whole units, at most the range): every unit of it is committed now and stays committed, so nothing else can take it later; units
 * freed after this stay with the heap.  The direct heap does this once the guest's donation is known (design rule: fixed things are reserved at start).
 * 0, or -ENOMEM when the backend refused a unit (what was committed stays, the budget is the held part). */
int ps5wl_bigheap_hold(struct ps5wl_bigheap *heap, uint64_t budget_bytes);
bool ps5wl_bigheap_enabled(const struct ps5wl_bigheap *heap);

void *ps5wl_bigheap_alloc(struct ps5wl_bigheap *heap, size_t size, size_t alignment);   /* whole pages; alignment 0 or a power of two up to a unit */
bool ps5wl_bigheap_owns(const struct ps5wl_bigheap *heap, const void *ptr);
size_t ps5wl_bigheap_usable(const struct ps5wl_bigheap *heap, const void *ptr);   /* 0 for a pointer that is not a block start of ours */
bool ps5wl_bigheap_free(struct ps5wl_bigheap *heap, void *ptr);   /* false: not ours, nothing done; the free site recorded is the caller's return address */
bool ps5wl_bigheap_free_site(struct ps5wl_bigheap *heap, void *ptr, uintptr_t site);   /* the same, with the caller's own free site (the router passes its caller's) */
void ps5wl_bigheap_flush(struct ps5wl_bigheap *heap);   /* the quarantine gives every block back now (host tests; the heap also drains it when it runs out of room) */
void ps5wl_bigheap_stats(struct ps5wl_bigheap *heap, struct ps5wl_bigheap_stats *out);

/* The console backends (ps5wl_bigheap_ps5.c): direct memory of the type the gpud thread stacks use, and the title's flexible memory. */
extern const struct ps5wl_bigheap_backend ps5wl_bigheap_ps5_direct_backend;
extern const struct ps5wl_bigheap_backend ps5wl_bigheap_ps5_flexible_backend;

#endif
