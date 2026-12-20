/* Small-object heap in front of the SDK allocator.  The SDK's libc heap is one mspace behind one mutex: the Venus compile rings (ACO, NIR and ralloc allocate
 * and free small objects by the million from a dozen threads) spent about 80% of their in-batch time asleep in pthread_mutex_lock under sceLibcMspaceCalloc
 * (10k voluntary context switches a second per ring).  glibc avoids that with per-thread arenas; this layer does it for blocks of up to 56 KiB without
 * thread-local storage (the SDK's emulated TLS allocates on first touch) and without a call into the SDK on the hot path:
 *
 *  - 32 shards, a thread's shard is a hash of pthread_self(); each shard has its own spin lock held for a few instructions and, per size class (24 classes,
 *    16 B .. 2 KiB, at most 25% apart), a list of spans that have a free slot.
 *  - a span is 16 KiB from the SDK allocator (the only SDK call, one per ~8-1000 objects), 16 KiB aligned, with a 64 byte header; the objects are carved from it
 *    by a bump index and recycled through the span's own free list.  The 19 large classes (2.5 .. 56 KiB, four per power of two) use 256 KiB spans aligned to 256 KiB (a
 *    block is at least 4 to a span, 10% tail waste at worst), spread over 4 shards, and may hold half of the byte cap in all: a size histogram of RADV / ACO / NIR
 *    compiles (kvmhost, 12 threads) has 97.9% of the allocations up to 2 KiB and 1.9% between 2 and 64 KiB, with the 32 KiB class (ACO's chunks) the largest in bytes.  A free goes to the shard that owns the span (a block may be freed by any thread).
 *  - ownership is by ADDRESS (a pointer's 16 KiB page is looked up in a lock-free registry, validated by a sequence counter; a span registers every one of its pages with
 *    its size order, so a pointer anywhere in a large span finds it), so free, realloc and
 *    usable_size route exactly like the large-block heap's, and a pointer from the SDK allocator or from the large-block heap is simply not ours.
 *  - a span that becomes empty goes back to the SDK allocator unless it is the shard's only span of that class; a byte cap bounds what the layer holds.  When no span of
 *    a class can be made (the cap, the SDK refused), a free slot in another shard's span of the class serves the request before the caller is sent to the SDK allocator.
 *
 * The layer only ever adds capacity: ps5wl_slab_alloc returns NULL whenever it does not serve a request (not initialised, size above 2 KiB, byte cap, the SDK
 * refused a span) and the caller then asks the next allocator.  No libc allocation, no thread-local storage, no printing.  Portable C11; host tests supply
 * __real_memalign / __real_free. */
#ifndef PS5WL_SLAB_H
#define PS5WL_SLAB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PS5WL_SLAB_SPAN ((size_t)16384)
#define PS5WL_SLAB_MAX ((size_t)65535)   /* just under the large-block heap's 64 KiB minimum: nothing is left between the two for the SDK allocator */
#define PS5WL_SLAB_ALIGN ((size_t)16)   /* every block is 16 byte aligned: what the SDK allocator promises */
#define PS5WL_SLAB_ALIGN_MAX ((size_t)4096)   /* ps5wl_slab_alloc_aligned serves alignments up to this */
/* The span registry has 2^PS5WL_SLAB_REG_BITS slots and is filled to half at most: 2^17 spans = 2 GiB at 16 KiB with 18 bits (a 64 MiB registry of 16384 slots capped the layer at
 * 128 MiB, 2^16 slots at 512 MiB, 2^17 at 1 GiB, and its default cap of 64 MiB was full two minutes into a game load). */
#define PS5WL_SLAB_REG_BITS 18u

struct ps5wl_slab_stats {
	uint64_t alloc_n, free_n, span_new, span_released, span_live, span_peak, max_bytes, double_frees, fallback_cap, fallback_sdk, registry_full;
	uint64_t steal, large_bytes;        /* blocks served from another shard's span after a span could not be made; bytes of 256 KiB spans held (the large classes' share of the cap) */
	uint64_t fallback_flex;             /* spans not made because the headroom hook said the flexible pool would fall below its floor */
	uint64_t span_reused, pool_spans;   /* spans taken from the pool of empty ones (no SDK call) and 16 KiB units held empty in it (counted in span_live and the cap) */
};

/* Enable the layer; max_bytes caps the span memory held at once.  Idempotent: the first call wins.  Returns false (layer stays off) for a zero cap. */
bool ps5wl_slab_init(uint64_t max_bytes);

/* A new span (not one from the pool of empty ones) is made only while `available()` (bytes the SDK allocator's pool can still grow by) stays at or above floor_bytes plus the span.
 * The cap is a bound on what the layer holds, not a reservation: nothing is taken before a block asks for it.  Without a hook (the host tests) only the cap applies. */
void ps5wl_slab_set_headroom(uint64_t (*available)(void), uint64_t floor_bytes);
void *ps5wl_slab_alloc_aligned(size_t size, size_t alignment);   /* NULL: not served; a power of two alignment up to PS5WL_SLAB_ALIGN_MAX, the block is bigger than size */

void *ps5wl_slab_alloc(size_t size);       /* NULL: not served (size 0 is served as one byte) */
size_t ps5wl_slab_usable(const void *ptr);   /* 0 for a pointer that is not a block of ours */
bool ps5wl_slab_free(void *ptr);           /* false: not ours, nothing done */
void ps5wl_slab_stats(struct ps5wl_slab_stats *out);

#endif
