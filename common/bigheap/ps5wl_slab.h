/* Small-object heap.  The SDK's libc heap is one mspace behind one mutex (the Venus compile rings, which allocate and free small objects by the million from a
 * dozen threads, spent about 80% of their in-batch time asleep on it), and its pages are wired from the console's small VM domain 0.  This layer serves blocks of
 * up to 64 KiB without a global lock, without thread-local storage (the SDK's emulated TLS allocates on first touch) and from spans of the page heaps
 * (ps5wl_bigheap.h: flexible memory, then guest pages), never from the SDK allocator:
 *
 *  - 32 shards, a thread's shard is a hash of pthread_self(); each shard has its own spin lock held for a few instructions and, per size class (24 classes,
 *    16 B .. 2 KiB, at most 25% apart), a list of spans that have a free slot.
 *  - a span is 16 KiB, 16 KiB aligned, with a 64 byte header; the objects are carved from it by a bump index and recycled through the span's own free list.  The
 *    large classes (2.5 .. 64 KiB, four per power of two) use 256 KiB spans aligned to 256 KiB, spread over 4 shards, and may hold three quarters of the byte cap.
 *    A free goes to the shard that owns the span (a block may be freed by any thread).
 *  - ownership is by ADDRESS (a pointer's 16 KiB page is looked up in a lock-free registry, validated by a sequence counter; a span registers every one of its pages with
 *    its size order, so a pointer anywhere in a large span finds it), so free, realloc and usable_size route exactly like the page heaps', and a pointer of a page
 *    heap or of the SDK allocator is simply not ours.
 *  - a span that becomes empty goes to a small pool of empty spans or back to its source; a byte cap bounds what the layer holds.  When no span of a class can be
 *    made (the cap, the source refused), a free slot in another shard's span of the class serves the request before the caller is refused.
 *  - the host memory of Venus devices (gpu-server/core/gpud_guest.c) has a slab of its own whose spans are guest pages: no block of the process's own lies between
 *    a game's, so when the game's device goes its spans are empty and Linux gets the pages back.  free, usable_size and realloc find a block of either by address.
 *
 * ps5wl_slab_alloc returns NULL whenever it does not serve a request (not initialised, size above PS5WL_SLAB_MAX, byte cap, the span source refused) and the router
 * then asks the page heaps.  No libc allocation, no thread-local storage, no printing.  Portable C11. */
#ifndef PS5WL_SLAB_H
#define PS5WL_SLAB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PS5WL_SLAB_SPAN ((size_t)16384)
#define PS5WL_SLAB_MAX ((size_t)65535)   /* just under the page heaps' 64 KiB threshold */
#define PS5WL_SLAB_ALIGN ((size_t)16)   /* every block is 16 byte aligned: what the SDK allocator promises */
#define PS5WL_SLAB_ALIGN_MAX ((size_t)4096)   /* ps5wl_slab_alloc_aligned serves alignments up to this */
/* The span registry has 2^PS5WL_SLAB_REG_BITS slots and is filled to half at most: 2^17 spans = 2 GiB at 16 KiB with 18 bits (a 64 MiB registry of 16384 slots capped the layer at
 * 128 MiB, 2^16 slots at 512 MiB, 2^17 at 1 GiB, and its default cap of 64 MiB was full two minutes into a game load). */
#define PS5WL_SLAB_REG_BITS 18u

struct ps5wl_slab_stats {
	uint64_t alloc_n, free_n, span_new, span_released, span_live, span_peak, max_bytes, double_frees, fallback_cap, fallback_span, registry_full;
	uint64_t steal, large_bytes;        /* blocks served from another shard's span after a span could not be made; bytes of 256 KiB spans held (the large classes' share of the cap) */
	uint64_t span_reused, pool_spans;   /* spans taken from the pool of empty ones (no span source call) and 16 KiB units held empty in it (counted in span_live and the cap) */
};

/* Where spans come from: alloc returns `bytes` (16 KiB or 256 KiB) aligned to `bytes`, or NULL; free takes a span back.  On the console these are the page heaps
 * (ps5wl_bigheap.h), never the SDK allocator. */
struct ps5wl_slab_spans {
	void *(*alloc)(size_t bytes);
	void (*free)(void *span);
};

/* Enable the layer; max_bytes caps the span memory held at once.  Idempotent: the first call wins.  Returns false (layer stays off) for a zero cap or a missing
 * span source. */
bool ps5wl_slab_init(uint64_t max_bytes, const struct ps5wl_slab_spans *spans);

void *ps5wl_slab_alloc_aligned(size_t size, size_t alignment);   /* NULL: not served; a power of two alignment up to PS5WL_SLAB_ALIGN_MAX, the block is bigger than size */

void *ps5wl_slab_alloc(size_t size);       /* NULL: not served (size 0 is served as one byte) */
size_t ps5wl_slab_usable(const void *ptr);   /* 0 for a pointer that is not a block of ours */
bool ps5wl_slab_free(void *ptr);           /* false: not ours, nothing done */
void ps5wl_slab_stats(struct ps5wl_slab_stats *out);

/* The Venus devices' slab. */
bool ps5wl_slab_device_init(uint64_t max_bytes, const struct ps5wl_slab_spans *spans);
void *ps5wl_slab_device_alloc(size_t size);
/* Called every fraction of a second by one thread: once the devices stopped allocating, or gave back half of what they held, every empty span goes back to its
 * source (true). */
bool ps5wl_slab_device_idle(void);
void ps5wl_slab_device_stats(struct ps5wl_slab_stats *out);

#endif
