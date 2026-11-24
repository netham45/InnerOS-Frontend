/* PS5 Venus direct-memory pool implementation. Include in exactly one PS5
 * implementation unit linked into the compositor/gpud process. The controller
 * owns prepare/register/unregister/release; vkr workers only alloc/free. */
#ifndef PS5WL_VENUS_POOL_H
#define PS5WL_VENUS_POOL_H

#include "../include/ps5wl_venus_direct.h"
#include "../include/ps5wl_gpu_budget.h"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>

#define PS5WL_VENUS_LEAF (2u * 1024u * 1024u)
#define PS5WL_VENUS_GRANULE (16u * 1024u)
#define PS5WL_VENUS_LOW_END (INT64_C(1) << 30)
#define PS5WL_VENUS_RADV_FLOOR (512u * 1024u * 1024u)
#define PS5WL_VENUS_VIDEO_MARGIN (64u * 1024u * 1024u)
#define PS5WL_VENUS_GUEST_LEAF (UINT64_C(1) << 30)

int64_t sceKernelGetDirectMemorySize(void);
int32_t sceKernelAvailableDirectMemorySize(int64_t, int64_t, size_t, int64_t *, size_t *);
int32_t sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t *);
int32_t sceKernelMapDirectMemory(void **, size_t, int, int, int64_t, size_t);
int32_t sceKernelMunmap(void *, size_t);
int32_t sceKernelReleaseDirectMemory(int64_t, size_t);
int32_t sceKernelMprotect(void *, size_t, int);

struct ps5wl_venus_block {
    size_t offset, span;
    size_t prev, next;
    uintptr_t serial;
    bool used;
};

/* One physically contiguous, core-exported range with its own free list.  Chunk 0 is the pool reserved before guest BOOT; further
 * chunks are taken from the console's remaining direct memory when a request does not fit (ps5wl_venus_set_ops) and given back by
 * ps5wl_venus_trim() once they have been idle. */
#define PS5WL_VENUS_MAX_CHUNKS 8u                    /* LKL_DMEMPOOL_MAX_POOLS */
#define PS5WL_VENUS_MAX_TOTAL (4ull << 30)           /* LKL_DMEMPOOL_MAX_BYTES */
#define PS5WL_VENUS_GROW_MIN (128u * 1024u * 1024u)
#define PS5WL_VENUS_TRIM_IDLE_MS 10000u

struct ps5wl_venus_chunk {
    void *address;
    int64_t physical;
    size_t length, free_bytes;
    size_t first, unused, recycled, node_count;
    struct ps5wl_venus_block *blocks;
    uint64_t handle;
    int (*arena_free)(int64_t, size_t);   /* set: the direct memory is a window run lent by the guest (ops->dmem_alloc), given back through this (kept here: the ops may be gone by the final release) */
    bool retiring;              /* being given back: no new allocation */
    uint64_t idle_since_ms;     /* fully free since (0: in use) */
    bool gpu_granted;           /* the whole mapping took GPU read/write access when it was mapped: no per-import grant is needed inside it */
};

static struct ps5wl_venus_chunk ps5wl_venus_chunks[PS5WL_VENUS_MAX_CHUNKS];

static struct {
    pthread_mutex_t mutex;
    pthread_mutex_t grow_mutex;  /* one SDK growth at a time; taken before mutex */
    void (*log)(const char *, ...);
    uintptr_t next_serial;
    const struct ps5wl_venus_ops *ops;
    int64_t guest_end, pool_end;
    unsigned grows, trims;
} ps5wl_venus_pool = { .mutex = PTHREAD_MUTEX_INITIALIZER, .grow_mutex = PTHREAD_MUTEX_INITIALIZER };
/* chunk 0 under its historical names */
#define ps5wl_venus_c0 (ps5wl_venus_chunks[0])

#define PS5WL_VENUS_GPU_PROT 0x33   /* CPU read/write + GPU read/write: what RADV's host-pointer import grants (PS5_KERNEL_PROT_*) */
/* One grant over the whole mapping of a chunk, right after it is mapped. A refusal is not an error: the chunk then stays CPU-only and every import
 * grants its own range. Runs outside the pool mutex. */
static bool ps5wl_venus_grant_gpu(void *mapping, size_t length)
{
    int32_t rc = sceKernelMprotect(mapping, length, PS5WL_VENUS_GPU_PROT);
    if (ps5wl_venus_pool.log)
        ps5wl_venus_pool.log("venus direct gpu grant va=%p size=%zu prot=0x%x rc=0x%x", mapping, length, PS5WL_VENUS_GPU_PROT, (unsigned)rc);
    return rc == 0;
}

static size_t ps5wl_venus_largest_locked(void)
{
    size_t largest = 0;
    for (unsigned c = 0; c < PS5WL_VENUS_MAX_CHUNKS; c++) {
        struct ps5wl_venus_chunk *ck = &ps5wl_venus_chunks[c];
        if (!ck->blocks || ck->retiring) continue;
        for (size_t i = ck->first; i; i = ck->blocks[i].next)
            if (!ck->blocks[i].used && ck->blocks[i].span > largest)
                largest = ck->blocks[i].span;
    }
    return largest;
}

/* Query the whole GiB-aligned upper run both before and after the reservation:
 * guest donor allocates 1 GiB extents, and a Venus reservation must not take
 * even one of the guest's whole GiB leaves. Keep our reservation below 1 GiB. */
static int ps5wl_venus_guest_budget_locked(int64_t pool_end, size_t guest_bytes)
{
    int64_t start = -1;
    size_t available = 0;
    int rc = sceKernelAvailableDirectMemorySize(PS5WL_VENUS_LOW_END, pool_end,
                                                PS5WL_VENUS_GUEST_LEAF,
                                                &start, &available);
    ps5wl_venus_pool.log("venus direct guest budget query rc=0x%x start=0x%llx largest=%zu need=%zu",
                         rc, (unsigned long long)start, available, guest_bytes);
    if (rc || start < PS5WL_VENUS_LOW_END ||
        ((uint64_t)start & (PS5WL_VENUS_GUEST_LEAF - 1)) ||
        available < guest_bytes || (uint64_t)start > (uint64_t)pool_end ||
        available > (uint64_t)pool_end - (uint64_t)start)
        return -ENOMEM;
    return 0;
}

/* Called only while holding mutex, for a failed prepare before guest BOOT or
 * after a confirmed HALT. Never release physical pages if unmap failed. */
static int ps5wl_venus_unmap_release_locked(void)
{
    int rc;
    if (ps5wl_venus_c0.address) {
        rc = sceKernelMunmap(ps5wl_venus_c0.address, ps5wl_venus_c0.length);
        ps5wl_venus_pool.log("venus direct SDK unmap va=%p size=%zu rc=0x%x",
                             ps5wl_venus_c0.address, ps5wl_venus_c0.length, rc);
        if (rc) return -EBUSY;
        ps5wl_venus_c0.address = NULL;
    }
    rc = sceKernelReleaseDirectMemory(ps5wl_venus_c0.physical, ps5wl_venus_c0.length);
    ps5wl_venus_pool.log("venus direct SDK release pa=0x%llx size=%zu rc=0x%x",
                         (unsigned long long)ps5wl_venus_c0.physical, ps5wl_venus_c0.length, rc);
    if (rc) return -EIO;
    free(ps5wl_venus_c0.blocks);
    ps5wl_venus_c0.blocks = NULL;
    ps5wl_venus_pool.log = NULL;
    ps5wl_venus_c0.physical = 0;
    ps5wl_venus_c0.length = ps5wl_venus_c0.free_bytes = 0;
    ps5wl_venus_c0.first = ps5wl_venus_c0.unused = 0;
    ps5wl_venus_c0.recycled = ps5wl_venus_c0.node_count = 0;
    return 0;
}

int ps5wl_venus_prepare(size_t requested_bytes, size_t guest_donation_bytes,
                        void (*log)(const char *, ...))
{
    if (!log || requested_bytes < PS5WL_VENUS_LEAF ||
        !guest_donation_bytes ||
        (guest_donation_bytes & (PS5WL_VENUS_GUEST_LEAF - 1)))
        return -EINVAL;
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    if (ps5wl_venus_c0.length) {
        pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
        return -EBUSY;
    }
    ps5wl_venus_pool.log = log;
    const int64_t pool_end = sceKernelGetDirectMemorySize();
    int64_t low_start = -1;
    size_t available = 0;
    int rc = pool_end > PS5WL_VENUS_LOW_END ?
        sceKernelAvailableDirectMemorySize(0, PS5WL_VENUS_LOW_END,
                                           PS5WL_VENUS_LEAF, &low_start, &available) : -1;
    log("venus direct low budget query rc=0x%x start=0x%llx largest=%zu requested=%zu pool_end=0x%llx",
        rc, (unsigned long long)low_start, available, requested_bytes,
        (unsigned long long)pool_end);
    const size_t preserved = PS5WL_VENUS_RADV_FLOOR + PS5WL_VENUS_VIDEO_MARGIN;
    const size_t wanted = requested_bytes & ~(size_t)(PS5WL_VENUS_LEAF - 1);
    size_t length = 0;
    int64_t selected = -1;
    bool high = false;
    /* The 8 GiB donor occupies [1,9) GiB of the 12 GiB pool. Reserve at
     * the TOP of the remaining physical range, never in its middle: leave
     * both the entire guest run and one contiguous GiB for RADV. The old low
     * allocation remains a fallback for the 11 GiB donor/older builds. */
    if (pool_end > PS5WL_VENUS_LOW_END &&
        guest_donation_bytes <= (uint64_t)(pool_end - PS5WL_VENUS_LOW_END)) {
        const int64_t guest_end = PS5WL_VENUS_LOW_END + (int64_t)guest_donation_bytes;
        if (wanted <= (uint64_t)(pool_end - guest_end) &&
            (uint64_t)(pool_end - guest_end) - wanted >= PS5WL_VENUS_GUEST_LEAF) {
            int64_t exact = (pool_end - (int64_t)wanted) &
                            ~(int64_t)(PS5WL_VENUS_LEAF - 1);
            int64_t found = -1;
            size_t span = 0;
            int probe = sceKernelAvailableDirectMemorySize(exact, exact + (int64_t)wanted,
                                                            PS5WL_VENUS_LEAF, &found, &span);
            log("venus direct top exact query rc=0x%x start=0x%llx found=0x%llx available=%zu requested=%zu guest_end=0x%llx",
                probe, (unsigned long long)exact, (unsigned long long)found,
                span, wanted, (unsigned long long)guest_end);
            if (!probe && found == exact && span >= wanted &&
                low_start >= 0 && available >= preserved &&
                !ps5wl_venus_guest_budget_locked(pool_end, guest_donation_bytes)) {
                selected = exact;
                length = wanted;
                high = true;
            }
        }
    }
    if (!high) {
        if (rc || low_start < 0 || low_start >= PS5WL_VENUS_LOW_END ||
            (low_start & (PS5WL_VENUS_LEAF - 1))) goto no_budget;
        size_t bounded = available;
        if (bounded > (size_t)(PS5WL_VENUS_LOW_END - low_start))
            bounded = (size_t)(PS5WL_VENUS_LOW_END - low_start);
        bounded &= ~(size_t)(PS5WL_VENUS_LEAF - 1);
        if (bounded <= preserved) goto no_budget;
        length = bounded - preserved;
        if (length > wanted) length = wanted;
        selected = low_start + (int64_t)bounded - (int64_t)length;
    }
    if (length < PS5WL_VENUS_LEAF ||
        ps5wl_venus_guest_budget_locked(pool_end, guest_donation_bytes)) goto no_budget;

    /* Alignment gaps can each cost an extra free-list node. Preallocate all
     * metadata once, before the SDK reservation; hot paths never malloc. */
    size_t pages = length / PS5WL_VENUS_GRANULE;
    if (pages > (SIZE_MAX / sizeof(*ps5wl_venus_c0.blocks) - 2) / 2)
        goto no_budget;
    size_t nodes = 2 * pages + 2; /* slot zero is the list sentinel */
    struct ps5wl_venus_block *blocks = calloc(nodes, sizeof(*blocks));
    if (!blocks) goto no_budget;
    int64_t physical = -1;
    rc = sceKernelAllocateDirectMemory(selected, selected + (int64_t)length,
                                       length, PS5WL_VENUS_LEAF, 12, &physical);
    log("venus direct SDK alloc site=%s range=[0x%llx,0x%llx) size=%zu type=12 rc=0x%x pa=0x%llx",
        high ? "top" : "low", (unsigned long long)selected,
        (unsigned long long)(selected + (int64_t)length),
        length, rc, (unsigned long long)physical);
    if (rc) { free(blocks); goto no_budget; }
    ps5wl_venus_c0.physical = physical;
    ps5wl_venus_c0.length = length;
    ps5wl_venus_c0.blocks = blocks;
    ps5wl_venus_c0.node_count = nodes;
    if (physical != selected || (physical & (PS5WL_VENUS_LEAF - 1))) goto bad_reservation;
    void *mapping = NULL;
    rc = sceKernelMapDirectMemory(&mapping, length, 0x03, 0,
                                  physical, PS5WL_VENUS_LEAF);
    log("venus direct SDK map pa=0x%llx size=%zu prot=0x03 flags=0 rc=0x%x va=%p",
        (unsigned long long)physical, length, rc, mapping);
    if (mapping) ps5wl_venus_c0.address = mapping;
    if (rc || !mapping || ((uintptr_t)mapping & (PS5WL_VENUS_LEAF - 1)))
        goto bad_reservation;
    ps5wl_venus_c0.gpu_granted = ps5wl_venus_grant_gpu(mapping, length);
    /* Verify both the untouched low RADV floor and the contiguous high
     * remainder. The exact top-window reservation must not split the host
     * GPU's largest allocatable run or reduce the eight donor GiB. */
    int64_t remaining_start = -1;
    size_t remaining = 0;
    rc = sceKernelAvailableDirectMemorySize(0, PS5WL_VENUS_LOW_END,
                                            PS5WL_VENUS_LEAF, &remaining_start, &remaining);
    log("venus direct post-map low query rc=0x%x start=0x%llx largest=%zu minimum=%zu",
        rc, (unsigned long long)remaining_start, remaining, preserved);
    if (rc || remaining_start < 0 ||
        remaining_start > PS5WL_VENUS_LOW_END - (int64_t)preserved ||
        remaining < preserved ||
        ps5wl_venus_guest_budget_locked(pool_end, guest_donation_bytes))
        goto bad_reservation;
    if (high) {
        const int64_t guest_end = PS5WL_VENUS_LOW_END + (int64_t)guest_donation_bytes;
        int64_t high_start = -1;
        size_t high_available = 0;
        rc = sceKernelAvailableDirectMemorySize(guest_end, pool_end,
                                                PS5WL_VENUS_LEAF, &high_start, &high_available);
        log("venus direct post-map high query rc=0x%x start=0x%llx largest=%zu minimum=%llu",
            rc, (unsigned long long)high_start, high_available,
            (unsigned long long)PS5WL_VENUS_GUEST_LEAF);
        if (rc || high_start != guest_end || high_available < PS5WL_VENUS_GUEST_LEAF)
            goto bad_reservation;
    }
    ps5wl_venus_c0.free_bytes = length;
    ps5wl_venus_c0.first = 1;
    ps5wl_venus_c0.unused = 2;
    blocks[1].span = length;
    log("venus direct reserved site=%s pa=0x%llx va=%p capacity=%zu retained_low=%zu guest_donation=%zu",
        high ? "top" : "low", (unsigned long long)physical, mapping, length,
        remaining, guest_donation_bytes);
    ps5wl_venus_pool.guest_end = PS5WL_VENUS_LOW_END + (int64_t)guest_donation_bytes;
    ps5wl_venus_pool.pool_end = pool_end;
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    return 0;
bad_reservation:
    rc = ps5wl_venus_unmap_release_locked();
    if (rc) { pthread_mutex_unlock(&ps5wl_venus_pool.mutex); return rc; }
no_budget:
    ps5wl_venus_pool.log = NULL;
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    return -ENOMEM;
}

int ps5wl_venus_mapping(void **address, size_t *length)
{
    if (!address || !length) return -EINVAL;
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    int rc = ps5wl_venus_c0.first ? 0 : -ENODEV;
    if (!rc) { *address = ps5wl_venus_c0.address; *length = ps5wl_venus_c0.length; }
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    return rc;
}

int ps5wl_venus_register(uint64_t pool_handle)
{
    if (!pool_handle) return -EINVAL;
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    int rc = !ps5wl_venus_c0.first ? -ENODEV :
             ps5wl_venus_c0.handle ? -EBUSY : 0;
    if (!rc) {
        ps5wl_venus_c0.handle = pool_handle;
        ps5wl_venus_pool.log("venus direct registered handle=0x%llx capacity=%zu",
                             (unsigned long long)pool_handle, ps5wl_venus_c0.length);
    }
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    return rc;
}

static size_t ps5wl_venus_live_locked(void)
{
    size_t live = 0;
    for (unsigned c = 0; c < PS5WL_VENUS_MAX_CHUNKS; c++)
        if (ps5wl_venus_chunks[c].blocks)
            live += ps5wl_venus_chunks[c].length - ps5wl_venus_chunks[c].free_bytes;
    return live;
}

int ps5wl_venus_unregister(uint64_t pool_handle)
{
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    int rc = !pool_handle || pool_handle != ps5wl_venus_c0.handle ? -EINVAL :
             ps5wl_venus_live_locked() != 0 ? -EBUSY : 0;
    if (!rc) {
        ps5wl_venus_pool.log("venus direct unregistered handle=0x%llx",
                             (unsigned long long)pool_handle);
        ps5wl_venus_c0.handle = 0;
    }
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    return rc;
}

int ps5wl_venus_ready(void)
{
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    int ready = ps5wl_venus_c0.first && ps5wl_venus_c0.handle != 0;
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    return ready;
}

int ps5wl_venus_capacity(size_t *length, size_t *free_bytes)
{
    if (!length || !free_bytes) return -EINVAL;
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    int rc = ps5wl_venus_c0.first ? 0 : -ENODEV;
    if (!rc) {
        *length = *free_bytes = 0;
        for (unsigned c = 0; c < PS5WL_VENUS_MAX_CHUNKS; c++) {
            if (!ps5wl_venus_chunks[c].blocks || ps5wl_venus_chunks[c].retiring) continue;
            *length += ps5wl_venus_chunks[c].length;
            *free_bytes += ps5wl_venus_chunks[c].free_bytes;
        }
    }
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    return rc;
}

/* 1 when [address, address+length) lies in a pool chunk that took GPU read/write access when it was mapped (ps5wl_venus_grant_gpu): RADV's
 * host-pointer import then skips its per-allocation sceKernelMprotect, which split the chunk's map entry at every allocation boundary and
 * was never undone. 0: not pool memory, or the chunk's grant was refused (the import grants its own range, as before). */
int ps5wl_venus_gpu_granted(const void *address, size_t length)
{
    if (!address || !length) return 0;
    int granted = 0;
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    for (unsigned c = 0; c < PS5WL_VENUS_MAX_CHUNKS && !granted; c++) {
        const struct ps5wl_venus_chunk *ck = &ps5wl_venus_chunks[c];
        if (!ck->blocks || !ck->address || ck->retiring || !ck->gpu_granted) continue;
        const uintptr_t at = (uintptr_t)address, base = (uintptr_t)ck->address;
        if (at >= base && at - base <= ck->length && length <= ck->length - (at - base))
            granted = 1;
    }
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    return granted;
}

/* The direct-memory address behind a pool mapping: RADV's host-pointer import (the Venus allocations) asks for it (dlsym) so that a sparse
 * resource can later map those same pages at its own addresses. 0 and *physical when [address, address+length) lies in one chunk. */
int ps5wl_venus_physical_of(const void *address, size_t length, uint64_t *physical)
{
    if (!address || !length || !physical) return -EINVAL;
    int rc = -ENOENT;
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    for (unsigned c = 0; c < PS5WL_VENUS_MAX_CHUNKS && rc; c++) {
        const struct ps5wl_venus_chunk *ck = &ps5wl_venus_chunks[c];
        if (!ck->blocks || !ck->address || ck->retiring) continue;
        const uintptr_t at = (uintptr_t)address, base = (uintptr_t)ck->address;
        if (at >= base && at - base <= ck->length && length <= ck->length - (at - base)) {
            *physical = (uint64_t)ck->physical + (at - base);
            rc = 0;
        }
    }
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    return rc;
}

void ps5wl_venus_set_ops(const struct ps5wl_venus_ops *ops)
{
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    ps5wl_venus_pool.ops = ops;
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
}

/* First-fit allocation inside one chunk (pool mutex held). 0 or -ENOMEM; fills out on success. */
static int ps5wl_venus_chunk_alloc_locked(struct ps5wl_venus_chunk *ck, size_t span, size_t alignment,
                                          struct ps5wl_venus_allocation *out)
{
    size_t choice = 0, offset = 0;
    if (span <= ck->free_bytes && ps5wl_venus_pool.next_serial != UINTPTR_MAX)
        for (size_t i = ck->first; i; i = ck->blocks[i].next) {
            struct ps5wl_venus_block *b = &ck->blocks[i];
            if (b->used || b->offset > SIZE_MAX - (alignment - 1)) continue;
            size_t aligned = (b->offset + alignment - 1) & ~(alignment - 1);
            if (aligned - b->offset > b->span || span > b->span - (aligned - b->offset))
                continue;
            size_t extra = (aligned != b->offset) +
                           (span < b->span - (aligned - b->offset));
            size_t available_nodes = ck->node_count - ck->unused;
            for (size_t n = ck->recycled; n && available_nodes < extra;
                 n = ck->blocks[n].next)
                available_nodes++;
            if (extra > available_nodes) continue;
            choice = i;
            offset = aligned;
            break;
        }
    if (!choice) return -ENOMEM;
    struct ps5wl_venus_block *b = &ck->blocks[choice];
    size_t prefix = offset - b->offset, suffix = b->span - prefix - span;
    if (prefix) {
        size_t n;
        if (ck->recycled) {
            n = ck->recycled;
            ck->recycled = ck->blocks[n].next;
        } else n = ck->unused++;
        ck->blocks[n] = (struct ps5wl_venus_block){
            .offset = offset, .span = b->span - prefix, .prev = choice, .next = b->next
        };
        if (b->next) ck->blocks[b->next].prev = n;
        b->span = prefix;
        b->next = n;
        choice = n;
        b = &ck->blocks[n];
    }
    if (suffix) {
        size_t n;
        if (ck->recycled) {
            n = ck->recycled;
            ck->recycled = ck->blocks[n].next;
        } else n = ck->unused++;
        ck->blocks[n] = (struct ps5wl_venus_block){
            .offset = offset + span, .span = suffix, .prev = choice, .next = b->next
        };
        if (b->next) ck->blocks[b->next].prev = n;
        b->next = n;
        b->span = span;
    }
    b->used = true;
    b->serial = ++ps5wl_venus_pool.next_serial;
    ck->free_bytes -= span;
    ck->idle_since_ms = 0;
    *out = (struct ps5wl_venus_allocation){
        .address = (char *)ck->address + offset,
        .span = span, .offset = offset,
        .pool_handle = ck->handle, .allocation_id = b->serial,
        .physical = (uint64_t)ck->physical + offset
    };
    return 0;
}

static int ps5wl_venus_try_alloc_locked(size_t span, size_t alignment, struct ps5wl_venus_allocation *out)
{
    for (unsigned c = 0; c < PS5WL_VENUS_MAX_CHUNKS; c++) {
        struct ps5wl_venus_chunk *ck = &ps5wl_venus_chunks[c];
        if (!ck->blocks || !ck->handle || ck->retiring) continue;
        if (!ps5wl_venus_chunk_alloc_locked(ck, span, alignment, out)) return 0;
    }
    return -ENOMEM;
}

/* Give a chunk's direct memory back after it was unmapped: an arena run to the arena (which never releases to the SDK), else the SDK. */
static int ps5wl_venus_dmem_release(int (*arena_free)(int64_t, size_t), int64_t physical, size_t len)
{
    return arena_free ? arena_free(physical, len) : sceKernelReleaseDirectMemory(physical, len);
}

/* Where a further chunk of `len` bytes can come from: the top of the high free run above the guest donation, else the low range
 * above the RADV floor (the same rules prepare() applies to chunk 0).  The remaining direct memory is bounded by the budget
 * (RADV keeps its reserve); the SDK is the final judge. Grow mutex held, pool mutex NOT held. */
static int ps5wl_venus_find_site(size_t len, int64_t *site)
{
    int64_t start = -1;
    size_t avail = 0;
    if (ps5wl_venus_pool.pool_end > ps5wl_venus_pool.guest_end &&
        !sceKernelAvailableDirectMemorySize(ps5wl_venus_pool.guest_end, ps5wl_venus_pool.pool_end,
                                            PS5WL_VENUS_LEAF, &start, &avail) &&
        start >= ps5wl_venus_pool.guest_end && avail >= len &&
        (uint64_t)start <= (uint64_t)ps5wl_venus_pool.pool_end &&
        avail <= (uint64_t)ps5wl_venus_pool.pool_end - (uint64_t)start) {
        *site = (start + (int64_t)avail - (int64_t)len) & ~(int64_t)(PS5WL_VENUS_LEAF - 1);
        if (*site >= start) return 0;
    }
    int64_t low = -1;
    size_t low_avail = 0;
    const size_t preserved = PS5WL_VENUS_RADV_FLOOR + PS5WL_VENUS_VIDEO_MARGIN;
    if (!sceKernelAvailableDirectMemorySize(0, PS5WL_VENUS_LOW_END, PS5WL_VENUS_LEAF, &low, &low_avail) &&
        low >= 0 && low < PS5WL_VENUS_LOW_END && !(low & (PS5WL_VENUS_LEAF - 1))) {
        size_t bounded = low_avail;
        if (bounded > (size_t)(PS5WL_VENUS_LOW_END - low)) bounded = (size_t)(PS5WL_VENUS_LOW_END - low);
        bounded &= ~(size_t)(PS5WL_VENUS_LEAF - 1);
        if (bounded > preserved && bounded - preserved >= len) {
            *site = low + (int64_t)bounded - (int64_t)len;
            return 0;
        }
    }
    return -ENOMEM;
}

/* Take another chunk from direct memory so that `span` fits. Called by a vkr worker when nothing fits (no SDK call otherwise ever
 * happens on a worker). 0 = a chunk was added (retry), else -errno. */
static int ps5wl_venus_grow(size_t span, size_t alignment)
{
    const struct ps5wl_venus_ops *ops = ps5wl_venus_pool.ops;
    if (!ops || !ops->export_range || !ops->release_range) return -ENOSYS;
    pthread_mutex_lock(&ps5wl_venus_pool.grow_mutex);
    int rc;
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    size_t total = 0;
    unsigned slot = PS5WL_VENUS_MAX_CHUNKS;
    for (unsigned c = 0; c < PS5WL_VENUS_MAX_CHUNKS; c++) {
        if (ps5wl_venus_chunks[c].blocks) total += ps5wl_venus_chunks[c].length;
        else if (c && slot == PS5WL_VENUS_MAX_CHUNKS) slot = c;
    }
    const bool ready = ps5wl_venus_c0.handle != 0;
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    if (!ready || slot == PS5WL_VENUS_MAX_CHUNKS || !ps5wl_venus_pool.pool_end) {
        pthread_mutex_unlock(&ps5wl_venus_pool.grow_mutex);
        return -ENOMEM;
    }
    /* chunk: the request plus alignment slack, at least GROW_MIN, in whole 2 MiB leaves; a smaller one when the budget cannot
     * pay for the preferred size */
    size_t need = span + alignment;
    need = (need + PS5WL_VENUS_LEAF - 1) & ~(size_t)(PS5WL_VENUS_LEAF - 1);
    size_t len = need > PS5WL_VENUS_GROW_MIN ? need : PS5WL_VENUS_GROW_MIN;
    if (len > PS5WL_VENUS_MAX_TOTAL - total) len = PS5WL_VENUS_MAX_TOTAL - total;
    if (len < need) { pthread_mutex_unlock(&ps5wl_venus_pool.grow_mutex); return -ENOMEM; }
    rc = ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_POOL, len);
    if (rc && len > need) { len = need; rc = ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_POOL, len); }
    if (rc) {
        ps5wl_venus_pool.log("venus direct grow refused by the direct budget: need=%zu rc=%d", need, rc);
        pthread_mutex_unlock(&ps5wl_venus_pool.grow_mutex);
        return -ENOMEM;
    }
    int64_t site = -1, physical = -1;
    void *mapping = NULL;
    uint64_t handle = 0;
    size_t nodes = 2 * (len / PS5WL_VENUS_GRANULE) + 2;
    struct ps5wl_venus_block *blocks = calloc(nodes, sizeof(*blocks));
    bool arena = false;
    rc = blocks ? 0 : -ENOMEM;
    if (!rc && ops->dmem_alloc) {                    /* guest RAM the guest lent first: it does not shrink the console's own direct memory */
        int64_t dm = -1;
        int arc = ops->dmem_alloc(len, PS5WL_VENUS_LEAF, &dm);
        ps5wl_venus_pool.log("venus direct grow arena alloc size=%zu rc=%d dmem=0x%llx", len, arc, (unsigned long long)dm);
        if (!arc && dm >= 0 && !(dm & (int64_t)(PS5WL_VENUS_LEAF - 1))) { physical = dm; arena = true; }
        else if (!arc) ops->dmem_free(dm, len);
    }
    if (!rc && !arena) rc = ps5wl_venus_find_site(len, &site);
    if (!rc && !arena) {
        rc = sceKernelAllocateDirectMemory(site, site + (int64_t)len, len, PS5WL_VENUS_LEAF, 12, &physical);
        ps5wl_venus_pool.log("venus direct grow alloc range=[0x%llx,0x%llx) size=%zu rc=0x%x pa=0x%llx",
                             (unsigned long long)site, (unsigned long long)(site + (int64_t)len), len, rc,
                             (unsigned long long)physical);
        if (!rc && physical != site) { sceKernelReleaseDirectMemory(physical, len); rc = -ENOMEM; }
        else if (rc) rc = -ENOMEM;
    }
    if (!rc) {
        int mrc = sceKernelMapDirectMemory(&mapping, len, 0x03, 0, physical, PS5WL_VENUS_LEAF);
        if (mrc || !mapping || ((uintptr_t)mapping & (PS5WL_VENUS_LEAF - 1))) {
            if (mapping) sceKernelMunmap(mapping, len);
            ps5wl_venus_dmem_release(arena ? ops->dmem_free : NULL, physical, len);
            rc = -ENOMEM;
        }
    }
    if (!rc) {
        rc = ops->export_range(mapping, len, &handle);
        if (rc || !handle) {
            ps5wl_venus_pool.log("venus direct grow export refused rc=%d", rc);
            sceKernelMunmap(mapping, len);
            ps5wl_venus_dmem_release(arena ? ops->dmem_free : NULL, physical, len);
            rc = -ENOMEM;
        }
    }
    if (rc) {
        free(blocks);
        ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_POOL, len);
        pthread_mutex_unlock(&ps5wl_venus_pool.grow_mutex);
        return -ENOMEM;
    }
    const bool gpu_granted = ps5wl_venus_grant_gpu(mapping, len);   /* before the pool mutex: a syscall over the whole chunk */
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    struct ps5wl_venus_chunk *ck = &ps5wl_venus_chunks[slot];
    *ck = (struct ps5wl_venus_chunk){
        .address = mapping, .physical = physical, .length = len, .free_bytes = len, .arena_free = arena ? ops->dmem_free : NULL,
        .first = 1, .unused = 2, .node_count = nodes, .blocks = blocks, .handle = handle,
        .idle_since_ms = 0, .gpu_granted = gpu_granted,
    };
    blocks[1].span = len;
    ps5wl_venus_pool.grows++;
    ps5wl_venus_pool.log("venus direct grew chunk=%u %s pa=0x%llx va=%p size=%zu handle=0x%llx chunks_bytes=%zu",
                         slot, arena ? "arena" : "sdk", (unsigned long long)physical, mapping, len, (unsigned long long)handle, total + len);
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    pthread_mutex_unlock(&ps5wl_venus_pool.grow_mutex);
    return 0;
}

int ps5wl_venus_alloc(size_t bytes, size_t alignment, struct ps5wl_venus_allocation *out)
{
    if (!out || out->address || !bytes || !alignment || (alignment & (alignment - 1)))
        return -EINVAL;
    if (alignment < PS5WL_VENUS_GRANULE) alignment = PS5WL_VENUS_GRANULE;
    if (bytes > SIZE_MAX - (PS5WL_VENUS_GRANULE - 1)) return -ENOMEM;
    size_t span = (bytes + PS5WL_VENUS_GRANULE - 1) & ~(size_t)(PS5WL_VENUS_GRANULE - 1);
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    if (!ps5wl_venus_c0.handle || !ps5wl_venus_c0.first) {
        pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
        return -ENODEV;
    }
    int rc = ps5wl_venus_try_alloc_locked(span, alignment, out);
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    if (rc && ps5wl_venus_pool.ops && !ps5wl_venus_grow(span, alignment)) {
        pthread_mutex_lock(&ps5wl_venus_pool.mutex);
        rc = ps5wl_venus_try_alloc_locked(span, alignment, out);
        pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    }
    /* Per-blob success/free logging would flood ps5log under Mesa buffer churn; the 15 s pool summary reports
     * occupancy. Keep refusals. */
    if (rc) {
        pthread_mutex_lock(&ps5wl_venus_pool.mutex);
        size_t cap = 0, fr = 0;
        for (unsigned c = 0; c < PS5WL_VENUS_MAX_CHUNKS; c++)
            if (ps5wl_venus_chunks[c].blocks) { cap += ps5wl_venus_chunks[c].length; fr += ps5wl_venus_chunks[c].free_bytes; }
        ps5wl_venus_pool.log("venus direct alloc refused requested=%zu alignment=%zu free=%zu largest=%zu capacity=%zu",
                             bytes, alignment, fr, ps5wl_venus_largest_locked(), cap);
        pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    }
    return rc ? -ENOMEM : 0;
}

void ps5wl_venus_free(struct ps5wl_venus_allocation *allocation)
{
    if (!allocation || !allocation->address) return;
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    struct ps5wl_venus_chunk *ck = NULL;
    size_t i = 0;
    for (unsigned c = 0; c < PS5WL_VENUS_MAX_CHUNKS && !i; c++) {
        struct ps5wl_venus_chunk *cand = &ps5wl_venus_chunks[c];
        if (!cand->blocks || !cand->handle || cand->handle != allocation->pool_handle) continue;
        for (size_t j = cand->first; j; j = cand->blocks[j].next)
            if (cand->blocks[j].used && cand->blocks[j].serial == allocation->allocation_id) { ck = cand; i = j; break; }
    }
    if (!i || allocation->address != (char *)ck->address + ck->blocks[i].offset ||
        allocation->offset != ck->blocks[i].offset ||
        allocation->span != ck->blocks[i].span) {
        if (ps5wl_venus_pool.log)
            ps5wl_venus_pool.log("venus direct free refused stale id=%llu offset=%llu span=%zu",
                                 (unsigned long long)allocation->allocation_id,
                                 (unsigned long long)allocation->offset, allocation->span);
        pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
        return;
    }
    struct ps5wl_venus_block *b = &ck->blocks[i];
    b->used = false;
    ck->free_bytes += b->span;
    if (b->prev && !ck->blocks[b->prev].used) {
        size_t prev = b->prev;
        struct ps5wl_venus_block *p = &ck->blocks[prev];
        p->span += b->span;
        p->next = b->next;
        if (b->next) ck->blocks[b->next].prev = prev;
        b->next = ck->recycled;
        ck->recycled = i;
        i = prev;
        b = p;
    }
    if (b->next && !ck->blocks[b->next].used) {
        size_t next = b->next;
        struct ps5wl_venus_block *n = &ck->blocks[next];
        b->span += n->span;
        b->next = n->next;
        if (b->next) ck->blocks[b->next].prev = i;
        n->next = ck->recycled;
        ck->recycled = next;
    }
    if (ck->free_bytes == ck->length) {            /* idle: ps5wl_venus_trim() may give a grown chunk back */
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ck->idle_since_ms = (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u + 1u;
    }
    *allocation = (struct ps5wl_venus_allocation){0};
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
}

/* Give back grown chunks that have been idle: stop new allocations on them, drop the core export (refused while a guest blob
 * mapping can still reach them), unmap, release the direct memory and its budget.  SDK calls: run it from the controller's
 * periodic tick, never from a vkr worker. now_ms is CLOCK_MONOTONIC ms.  Returns the number of chunks given back. */
int ps5wl_venus_trim(uint64_t now_ms, bool force)
{
    const struct ps5wl_venus_ops *ops = ps5wl_venus_pool.ops;
    int released = 0;
    if (!ops || !ops->release_range) return 0;
    for (unsigned c = 1; c < PS5WL_VENUS_MAX_CHUNKS; c++) {
        pthread_mutex_lock(&ps5wl_venus_pool.grow_mutex);
        pthread_mutex_lock(&ps5wl_venus_pool.mutex);
        struct ps5wl_venus_chunk *ck = &ps5wl_venus_chunks[c];
        bool due = ck->blocks && ck->free_bytes == ck->length && ck->idle_since_ms &&
                   (force || now_ms + 1u >= ck->idle_since_ms + PS5WL_VENUS_TRIM_IDLE_MS);
        if (due) ck->retiring = true;
        uint64_t handle = ck->handle;
        size_t len = ck->length;
        pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
        if (due) {
            /* The core's RELEASE is the busy check: it refuses (EBUSY) while any guest blob slot still maps the chunk and, once
             * it succeeds, no new mapping can reference it. */
            int rc = handle ? ops->release_range(handle) : 0;
            int mrc = 0, drc = 0;
            if (!rc) {
                mrc = sceKernelMunmap(ck->address, len);
                if (!mrc) drc = ps5wl_venus_dmem_release(ck->arena_free, ck->physical, len);
            }
            pthread_mutex_lock(&ps5wl_venus_pool.mutex);
            if (!rc && !mrc && !drc) {
                ps5wl_venus_pool.log("venus direct trimmed chunk=%u pa=0x%llx size=%zu handle=0x%llx", c,
                                     (unsigned long long)ck->physical, len, (unsigned long long)handle);
                free(ck->blocks);
                *ck = (struct ps5wl_venus_chunk){0};
                ps5wl_venus_pool.trims++;
                released++;
                pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
                ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_POOL, len);
            } else {
                /* a mapping may still exist, or an SDK call failed: keep the chunk, allocatable again, retry later */
                ps5wl_venus_pool.log("venus direct trim of chunk=%u deferred rc=%d munmap=0x%x release=0x%x", c, rc, mrc, drc);
                ck->retiring = false;
                if (rc == 0) ck->handle = 0;     /* the export is gone: unusable (never allocatable) until its memory is returned */
                ck->idle_since_ms = now_ms + 1u;
                pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
            }
        }
        pthread_mutex_unlock(&ps5wl_venus_pool.grow_mutex);
    }
    return released;
}

int ps5wl_venus_release(bool guest_halted)
{
    if (!guest_halted) return -EBUSY;
    pthread_mutex_lock(&ps5wl_venus_pool.grow_mutex);        /* no growth or trim in flight */
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    if (!ps5wl_venus_c0.length) {
        pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
        pthread_mutex_unlock(&ps5wl_venus_pool.grow_mutex);
        return 0;
    }
    if (ps5wl_venus_c0.handle || ps5wl_venus_live_locked()) {
        ps5wl_venus_pool.log("venus direct release refused handle=0x%llx live=%zu",
                             (unsigned long long)ps5wl_venus_c0.handle, ps5wl_venus_live_locked());
        pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
        pthread_mutex_unlock(&ps5wl_venus_pool.grow_mutex);
        return -EBUSY;
    }
    /* After HALT the core has dropped every export: grown chunks only need their mapping and memory returned. */
    for (unsigned c = 1; c < PS5WL_VENUS_MAX_CHUNKS; c++) {
        struct ps5wl_venus_chunk *ck = &ps5wl_venus_chunks[c];
        if (!ck->blocks) continue;
        int mrc = sceKernelMunmap(ck->address, ck->length);
        if (mrc) { pthread_mutex_unlock(&ps5wl_venus_pool.mutex); pthread_mutex_unlock(&ps5wl_venus_pool.grow_mutex); return -EBUSY; }
        int drc = ps5wl_venus_dmem_release(ck->arena_free, ck->physical, ck->length);
        if (drc) { ck->address = NULL; pthread_mutex_unlock(&ps5wl_venus_pool.mutex); pthread_mutex_unlock(&ps5wl_venus_pool.grow_mutex); return -EIO; }
        ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_POOL, ck->length);
        free(ck->blocks);
        *ck = (struct ps5wl_venus_chunk){0};
    }
    int rc = ps5wl_venus_unmap_release_locked();
    ps5wl_venus_pool.guest_end = ps5wl_venus_pool.pool_end = 0;
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    pthread_mutex_unlock(&ps5wl_venus_pool.grow_mutex);
    return rc;
}
#endif
