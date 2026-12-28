/* Page heaps over fixed budgets of explicitly mapped memory, so that the process heap never grows through the SDK allocator (whose pages are wired from the
 * console's small VM domain 0).  Three instances:
 *  - ps5wl_bigheap_flexible: blocks of 64 KiB and more and the small-object heap's spans (ps5wl_slab.c), from the title's flexible memory
 *    (compositor/src/runtime.h);
 *  - ps5wl_bigheap_guest: what flexible memory cannot hold, in pages the guest gave the GPU server (gpu-server/core/gpud_guest.c, the arena).  There is no fixed
 *    block behind it: Linux has what is not in use here.  The drivers' own memory lies in the same addresses, so the heap may use any of them;
 *  - ps5wl_bigheap_device: the host memory of Venus devices, in such pages too, in the same address range but never in a unit of the other: a game's units are
 *    all free when it ends.
 * The router (ps5wl_heap_route.c) asks the first two in that order; when both refuse, it waits for the guest's next pages (ps5wl_heap_route_wait).  The aim is the Linux picture, where a Vulkan client's SPIR-V
 * copies, pipeline caches and command buffers are ordinary memory of a process of its own: here the same objects of up to ~15 concurrent Venus contexts live
 * in the one host process.
 *
 * A heap is one address range reserved at init; memory is committed into it in 2 MiB units up to the heap's budget.  A unit that becomes free goes back, beyond
 * a small slack (none for guest pages), so a burst does not keep memory after it ends and a mostly empty heap does not hold whole large chunks.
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
#define PS5WL_BIGHEAP_MAX_BLOCK ((size_t)(32u << 20))       /* the flexible heap refuses larger blocks: one would take most of what the system needs */
#define PS5WL_BIGHEAP_GUEST_MAX_BLOCK ((size_t)2 << 30)     /* the same for the two heaps in guest pages (a 4K picture is 32 MiB, the desktop's wallpaper more) */
#define PS5WL_BIGHEAP_MAX_RANGE ((uint64_t)2 << 30)         /* bound of the flexible heap's address range (and of its static run tables) */
#define PS5WL_BIGHEAP_GUEST_RANGE ((uint64_t)8 << 30)       /* the same for the two heaps in guest pages: the whole arena */

struct ps5wl_bigheap_backend {
	/* Reserve len bytes of address space (a multiple of the unit, unit aligned) with no memory behind it; 0 on success. */
	int (*reserve)(size_t len, void **base);
	/* Put memory (zero or not) behind [at, at + len), one unit inside the reservation; 0 on success.  `cookie` is handed back to decommit. */
	int (*commit)(void *at, size_t len, uint64_t *cookie);
	/* Give that memory back, leaving [at, at + len) reserved; 0 on success.  On failure the memory stays where it was and the heap keeps it. */
	int (*decommit)(void *at, size_t len, uint64_t cookie);
	/* Instead of commit, for a range the backend shares out itself: `len` bytes (whole units) at a unit-aligned address of its choice inside the reservation,
	 * or NULL.  Its decommit takes single units and cannot fail. */
	void *(*place)(size_t len);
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
extern struct ps5wl_bigheap *const ps5wl_bigheap_flexible;
extern struct ps5wl_bigheap *const ps5wl_bigheap_guest;
extern struct ps5wl_bigheap *const ps5wl_bigheap_device;

/* Enable a heap: reserves an address range of range_bytes (whole units, at most the heap's bound above), commits nothing; at most budget_bytes are committed at
 * once.  Idempotent: the first successful call wins.  Returns false (the heap stays off) for a missing backend, a range under one unit or a refused reservation. */
bool ps5wl_bigheap_init(struct ps5wl_bigheap *heap, const struct ps5wl_bigheap_backend *backend, uint64_t range_bytes, uint64_t budget_bytes);
bool ps5wl_bigheap_enabled(const struct ps5wl_bigheap *heap);

void *ps5wl_bigheap_alloc(struct ps5wl_bigheap *heap, size_t size, size_t alignment);   /* whole pages; alignment 0 or a power of two up to a unit */
void ps5wl_bigheap_retry(struct ps5wl_bigheap *heap);   /* the next request asks the backend for memory, however lately it refused */
bool ps5wl_bigheap_owns(const struct ps5wl_bigheap *heap, const void *ptr);
size_t ps5wl_bigheap_usable(const struct ps5wl_bigheap *heap, const void *ptr);   /* 0 for a pointer that is not a block start of ours */
bool ps5wl_bigheap_free(struct ps5wl_bigheap *heap, void *ptr);   /* false: not ours, nothing done; the free site recorded is the caller's return address */
bool ps5wl_bigheap_free_site(struct ps5wl_bigheap *heap, void *ptr, uintptr_t site);   /* the same, with the caller's own free site (the router passes its caller's) */
void ps5wl_bigheap_flush(struct ps5wl_bigheap *heap);   /* the quarantine gives every block back now (host tests; the heap also drains it when it runs out of room) */
void ps5wl_bigheap_stats(struct ps5wl_bigheap *heap, struct ps5wl_bigheap_stats *out);

/* The console backend over the title's flexible memory (ps5wl_bigheap_ps5.c). */
extern const struct ps5wl_bigheap_backend ps5wl_bigheap_ps5_flexible_backend;

#endif
