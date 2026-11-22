/* PS5 virgl staging: one main-thread direct allocation, then only CPU-side
 * suballocations on vtest workers. Include in exactly one implementation unit. */
#ifndef PS5WL_PS5_STAGING_POOL_H
#define PS5WL_PS5_STAGING_POOL_H

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/mman.h>

#define PS5WL_STAGING_LEAF (2u * 1024u * 1024u)
#define PS5WL_STAGING_GRANULE (16u * 1024u)
#define PS5WL_STAGING_BYTES (256u * 1024u * 1024u)
#define PS5WL_STAGING_MIN (64u * 1024u * 1024u)
#define PS5WL_STAGING_LOW_END (INT64_C(1) << 30)
#define PS5WL_STAGING_LOW_RESERVE (512u * 1024u * 1024u)
#define PS5WL_STAGING_VIDEO_MARGIN (64u * 1024u * 1024u)
#define PS5WL_STAGING_NODES (PS5WL_STAGING_BYTES / PS5WL_STAGING_GRANULE + 1)

int32_t sceKernelAvailableDirectMemorySize(int64_t, int64_t, size_t, int64_t *, size_t *);
int32_t sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t *);
int32_t sceKernelMapDirectMemory(void **, size_t, int, int, int64_t, size_t);
int32_t sceKernelMunmap(void *, size_t);
int32_t sceKernelReleaseDirectMemory(int64_t, size_t);

struct ps5wl_staging_block {
    size_t offset, span;
    uint32_t prev, next;
    bool used;
};
struct ps5wl_staging_allocation {
    void *address;
    size_t span;
    uint32_t block;
};
struct ps5wl_staging_pool {
    pthread_mutex_t mutex;
    void (*log)(const char *, ...);
    void *address;
    int64_t physical;
    size_t length, free_bytes;
    uint32_t first, unused, recycled;
    struct ps5wl_staging_block blocks[PS5WL_STAGING_NODES];
};

static inline size_t ps5wl_staging_largest_locked(const struct ps5wl_staging_pool *pool)
{
    size_t largest = 0;
    for (uint32_t i = pool->first; i; i = pool->blocks[i].next)
        if (!pool->blocks[i].used && pool->blocks[i].span > largest)
            largest = pool->blocks[i].span;
    return largest;
}

static inline void ps5wl_staging_usage(struct ps5wl_staging_pool *pool,
                                        size_t *length, size_t *free_bytes)
{
    pthread_mutex_lock(&pool->mutex);
    *length = pool->length;
    *free_bytes = pool->free_bytes;
    pthread_mutex_unlock(&pool->mutex);
}

static inline void ps5wl_staging_report(struct ps5wl_staging_pool *pool, uint32_t id,
                                 size_t bytes, size_t span, int status,
                                 const char *kind)
{
    pthread_mutex_lock(&pool->mutex);
    pool->log("gpud staging %s id=%u requested=%zu span=%zu status=%d free=%zu largest=%zu",
              kind, id, bytes, span, status, pool->free_bytes,
              ps5wl_staging_largest_locked(pool));
    pthread_mutex_unlock(&pool->mutex);
}

/* All SDK calls belong to this startup path and whole-pool shutdown, never
 * to an allocation/free path. Retain 512 MiB contiguous low for RADV plus
 * another 64 MiB margin for VideoOut before taking up to 256 MiB. */
static int ps5wl_staging_prepare(struct ps5wl_staging_pool *pool)
{
    pthread_mutex_lock(&pool->mutex);
    if (pool->address) {
        int status = pool->first ? 0 : -EBUSY;
        pthread_mutex_unlock(&pool->mutex);
        return status;
    }
    if (pool->length) { pthread_mutex_unlock(&pool->mutex); return -EBUSY; }
    int64_t start = -1;
    size_t available = 0;
    pool->log("gpud staging SDK query begin thread=%p range=[0,0x%llx) align=%u bytes=%u",
              (void *)(uintptr_t)pthread_self(), (unsigned long long)PS5WL_STAGING_LOW_END,
              PS5WL_STAGING_LEAF, PS5WL_STAGING_BYTES);
    int rc = sceKernelAvailableDirectMemorySize(0, PS5WL_STAGING_LOW_END,
                                                PS5WL_STAGING_LEAF, &start, &available);
    pool->log("gpud staging SDK query end thread=%p rc=0x%x physical=0x%llx largest=%zu",
              (void *)(uintptr_t)pthread_self(), rc, (unsigned long long)start, available);
    if (rc || start < 0 || start >= PS5WL_STAGING_LOW_END ||
        (start & (PS5WL_STAGING_LEAF - 1))) goto unavailable;
    size_t bounded = available;
    if (bounded > (size_t)(PS5WL_STAGING_LOW_END - start))
        bounded = (size_t)(PS5WL_STAGING_LOW_END - start);
    bounded &= ~(size_t)(PS5WL_STAGING_LEAF - 1);
    if (bounded < PS5WL_STAGING_MIN + PS5WL_STAGING_LOW_RESERVE +
                  PS5WL_STAGING_VIDEO_MARGIN) goto unavailable;
    size_t length = bounded - PS5WL_STAGING_LOW_RESERVE - PS5WL_STAGING_VIDEO_MARGIN;
    if (length > PS5WL_STAGING_BYTES) length = PS5WL_STAGING_BYTES;
    length &= ~(size_t)(PS5WL_STAGING_LEAF - 1);
    if (length < PS5WL_STAGING_MIN) goto unavailable;
    /* Keep the beginning of the contiguous free run available to RADV. */
    int64_t selected = start + (int64_t)bounded - (int64_t)length;
    int64_t physical = -1;
    pool->log("gpud staging SDK alloc begin thread=%p range=[0x%llx,0x%llx) size=%zu type=12 align=%u low_remainder=%zu worst_pt_pages=%zu",
              (void *)(uintptr_t)pthread_self(), (unsigned long long)selected,
              (unsigned long long)(selected + (int64_t)length), length,
              PS5WL_STAGING_LEAF, bounded - length, length / PS5WL_STAGING_LEAF);
    rc = sceKernelAllocateDirectMemory(selected, selected + (int64_t)length,
                                       length, PS5WL_STAGING_LEAF, 12, &physical);
    pool->log("gpud staging SDK alloc end thread=%p rc=0x%x physical=0x%llx size=%zu",
              (void *)(uintptr_t)pthread_self(), rc, (unsigned long long)physical,
              length);
    if (rc) goto unavailable;
    pool->physical = physical;
    pool->length = length;
    if (physical != selected || (physical & (PS5WL_STAGING_LEAF - 1))) goto release_failed_map;
    void *mapping = NULL;
    pool->log("gpud staging SDK map begin thread=%p physical=0x%llx size=%zu prot=0x03 flags=0 align=%u",
              (void *)(uintptr_t)pthread_self(), (unsigned long long)physical,
              pool->length, PS5WL_STAGING_LEAF);
    rc = sceKernelMapDirectMemory(&mapping, pool->length, 0x03, 0, physical, PS5WL_STAGING_LEAF);
    pool->log("gpud staging SDK map end thread=%p rc=0x%x va=%p physical=0x%llx va_align=0x%llx phys_align=0x%llx",
              (void *)(uintptr_t)pthread_self(), rc, mapping, (unsigned long long)physical,
              (unsigned long long)((uintptr_t)mapping & (PS5WL_STAGING_LEAF - 1)),
              (unsigned long long)(physical & (PS5WL_STAGING_LEAF - 1)));
    if (mapping) pool->address = mapping;
    if (rc || !mapping) goto release_failed_map;
    if ((uintptr_t)mapping & (PS5WL_STAGING_LEAF - 1)) goto release_failed_map;
    int64_t remaining_start = -1;
    size_t remaining = 0;
    pool->log("gpud staging SDK post-map query begin thread=%p range=[0,0x%llx) align=%u",
              (void *)(uintptr_t)pthread_self(), (unsigned long long)PS5WL_STAGING_LOW_END,
              PS5WL_STAGING_LEAF);
    rc = sceKernelAvailableDirectMemorySize(0, PS5WL_STAGING_LOW_END,
                                            PS5WL_STAGING_LEAF, &remaining_start, &remaining);
    pool->log("gpud staging SDK post-map query end thread=%p rc=0x%x physical=0x%llx largest=%zu",
              (void *)(uintptr_t)pthread_self(), rc,
              (unsigned long long)remaining_start, remaining);
    if (rc || remaining_start < 0 ||
        remaining_start > PS5WL_STAGING_LOW_END - PS5WL_STAGING_LOW_RESERVE ||
        remaining < PS5WL_STAGING_LOW_RESERVE)
        goto release_failed_map;
    pool->free_bytes = pool->length;
    pool->first = 1;
    pool->unused = 2;
    pool->blocks[1] = (struct ps5wl_staging_block){.span = pool->length};
    pool->log("gpud staging ready physical=0x%llx va=%p bytes=%zu low_contiguous_retained=%zu",
              (unsigned long long)physical, mapping, pool->length, bounded - pool->length);
    pthread_mutex_unlock(&pool->mutex);
    return 0;
release_failed_map:
    if (pool->address) {
        pool->log("gpud staging SDK unmap begin thread=%p va=%p size=%zu", (void *)(uintptr_t)pthread_self(), pool->address, pool->length);
        rc = sceKernelMunmap(pool->address, pool->length);
        pool->log("gpud staging SDK unmap end thread=%p rc=0x%x", (void *)(uintptr_t)pthread_self(), rc);
        if (rc) { pthread_mutex_unlock(&pool->mutex); return -EBUSY; }
        pool->address = NULL;
    }
    pool->log("gpud staging SDK release begin thread=%p physical=0x%llx size=%zu", (void *)(uintptr_t)pthread_self(), (unsigned long long)pool->physical, pool->length);
    rc = sceKernelReleaseDirectMemory(pool->physical, pool->length);
    pool->log("gpud staging SDK release end thread=%p rc=0x%x", (void *)(uintptr_t)pthread_self(), rc);
    if (rc) { pthread_mutex_unlock(&pool->mutex); return -EIO; }
    pool->length = 0;
unavailable:
    pool->log("gpud staging unavailable low_largest=%zu min=%u max=%u radv_floor=%u video_margin=%u",
              available, PS5WL_STAGING_MIN, PS5WL_STAGING_BYTES,
              PS5WL_STAGING_LOW_RESERVE, PS5WL_STAGING_VIDEO_MARGIN);
    pthread_mutex_unlock(&pool->mutex);
    return -ENOMEM;
}

static int ps5wl_staging_alloc(struct ps5wl_staging_pool *pool, uint32_t id,
                               size_t bytes, struct ps5wl_staging_allocation *out)
{
    pthread_mutex_lock(&pool->mutex);
    size_t span = bytes && bytes <= SIZE_MAX - (PS5WL_STAGING_GRANULE - 1) ?
                  (bytes + PS5WL_STAGING_GRANULE - 1) & ~(size_t)(PS5WL_STAGING_GRANULE - 1) : 0;
    uint32_t choice = 0;
    if (pool->address && !out->address && span && span <= pool->free_bytes)
        for (uint32_t i = pool->first; i; i = pool->blocks[i].next)
            if (!pool->blocks[i].used && pool->blocks[i].span >= span) {
                choice = i;
                break;
            }
    if (choice && pool->blocks[choice].span > span) {
        if (!pool->recycled && pool->unused >= PS5WL_STAGING_NODES) choice = 0;
        else {
            uint32_t next;
            if (pool->recycled) {
                next = pool->recycled;
                pool->recycled = pool->blocks[next].next;
            } else {
                next = pool->unused++;
            }
            struct ps5wl_staging_block *block = &pool->blocks[choice];
            pool->blocks[next] = (struct ps5wl_staging_block){
                .offset = block->offset + span, .span = block->span - span,
                .prev = choice, .next = block->next};
            if (block->next) pool->blocks[block->next].prev = next;
            block->next = next;
            block->span = span;
        }
    }
    if (choice) {
        pool->blocks[choice].used = true;
        pool->free_bytes -= span;
        *out = (struct ps5wl_staging_allocation){
            .address = (char *)pool->address + pool->blocks[choice].offset,
            .span = span, .block = choice};
    }
    pool->log("gpud staging alloc id=%u requested=%zu span=%zu status=%d free=%zu largest=%zu",
              id, bytes, span, choice ? 0 : ENOMEM, pool->free_bytes,
              ps5wl_staging_largest_locked(pool));
    pthread_mutex_unlock(&pool->mutex);
    return choice ? 0 : ENOMEM;
}

static void ps5wl_staging_free(struct ps5wl_staging_pool *pool, uint32_t id,
                               struct ps5wl_staging_allocation *allocation)
{
    if (!allocation->address) return;
    pthread_mutex_lock(&pool->mutex);
    uint32_t i = allocation->block;
    struct ps5wl_staging_block *block = &pool->blocks[i];
    block->used = false;
    pool->free_bytes += block->span;
    if (block->prev && !pool->blocks[block->prev].used) {
        uint32_t prev = block->prev;
        pool->blocks[prev].span += block->span;
        pool->blocks[prev].next = block->next;
        if (block->next) pool->blocks[block->next].prev = prev;
        pool->blocks[i].next = pool->recycled;
        pool->recycled = i;
        i = prev;
        block = &pool->blocks[i];
    }
    if (block->next && !pool->blocks[block->next].used) {
        uint32_t next = block->next;
        block->span += pool->blocks[next].span;
        block->next = pool->blocks[next].next;
        if (block->next) pool->blocks[block->next].prev = i;
        pool->blocks[next].next = pool->recycled;
        pool->recycled = next;
    }
    pool->log("gpud staging free id=%u span=%zu free=%zu largest=%zu", id,
              allocation->span, pool->free_bytes, ps5wl_staging_largest_locked(pool));
    *allocation = (struct ps5wl_staging_allocation){0};
    pthread_mutex_unlock(&pool->mutex);
}

/* Backing chooses the preferred budget first, then the other on ENOMEM.
 * A quota refusal is an anonymous ENOMEM too: it must not prevent a small
 * resource from using a free direct-pool span. Status -1 means not tried. */
struct ps5wl_staging_backing_result {
    void *address;
    int anonymous_status, direct_status;
    bool anonymous;
};

#ifndef PS5WL_STAGING_MMAP
#define PS5WL_STAGING_MMAP mmap
#endif

static int ps5wl_staging_backing_anonymous(size_t bytes, size_t small_live,
                                            size_t small_limit,
                                            struct ps5wl_staging_backing_result *result)
{
    if (bytes > small_limit || small_live > small_limit - bytes)
        return result->anonymous_status = ENOMEM;
    void *address = PS5WL_STAGING_MMAP(NULL, bytes, PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANON, -1, 0);
    if (address == MAP_FAILED)
        return result->anonymous_status = errno;
    result->address = address;
    result->anonymous = true;
    return result->anonymous_status = 0;
}

static int ps5wl_staging_backing_take(struct ps5wl_staging_pool *pool, uint32_t id,
                                      size_t bytes, bool prefer_direct,
                                      size_t small_live, size_t small_limit,
                                      struct ps5wl_staging_allocation *direct,
                                      struct ps5wl_staging_backing_result *result)
{
    *result = (struct ps5wl_staging_backing_result){
        .anonymous_status = -1, .direct_status = -1};
    if (prefer_direct) {
        result->direct_status = ps5wl_staging_alloc(pool, id, bytes, direct);
        if (!result->direct_status) {
            result->address = direct->address;
            return 0;
        }
        return ps5wl_staging_backing_anonymous(bytes, small_live, small_limit, result);
    }
    int rc = ps5wl_staging_backing_anonymous(bytes, small_live, small_limit, result);
    if (rc != ENOMEM) return rc;
    result->direct_status = ps5wl_staging_alloc(pool, id, bytes, direct);
    if (!result->direct_status) {
        result->address = direct->address;
        return 0;
    }
    return result->direct_status;
}

/* A full 256 MiB guest backing can occupy every byte of the pool. The
 * readback scratch still needs at most one 2 MiB leaf, so only that scratch
 * may fall back to the existing, separately bounded small-anonymous quota.
 * Callers hold the virgl lock while reading/updating small_live. */
static int ps5wl_staging_snapshot_take(struct ps5wl_staging_pool *pool,
                                      uint32_t id, size_t bytes,
                                      size_t *small_live, size_t small_limit,
                                      struct ps5wl_staging_allocation *out,
                                      bool *anonymous)
{
    int rc = ps5wl_staging_alloc(pool, id, bytes, out);
    if (!rc) {
        *anonymous = false;
        return 0;
    }
    if (bytes > PS5WL_STAGING_LEAF || bytes > small_limit ||
        *small_live > small_limit - bytes)
        return ENOMEM;
    void *memory = malloc(bytes);
    if (!memory) return ENOMEM;
    *out = (struct ps5wl_staging_allocation){.address = memory, .span = bytes};
    *small_live += bytes;
    *anonymous = true;
    pool->log("gpud staging PULL scratch anonymous id=%u bytes=%zu small_live=%zu",
              id, bytes, *small_live);
    return 0;
}

/* Called strictly after all workers, vrend cleanup and vkr fini have returned. */
static int ps5wl_staging_release(struct ps5wl_staging_pool *pool)
{
    pthread_mutex_lock(&pool->mutex);
    if (!pool->length) { pthread_mutex_unlock(&pool->mutex); return 0; }
    if (pool->address && pool->first && pool->free_bytes != pool->length) {
        pool->log("gpud staging release refused live=%zu", pool->length - pool->free_bytes);
        pthread_mutex_unlock(&pool->mutex);
        return -EBUSY;
    }
    int rc;
    if (pool->address) {
        pool->log("gpud staging SDK unmap begin thread=%p va=%p size=%zu", (void *)(uintptr_t)pthread_self(), pool->address, pool->length);
        rc = sceKernelMunmap(pool->address, pool->length);
        pool->log("gpud staging SDK unmap end thread=%p rc=0x%x", (void *)(uintptr_t)pthread_self(), rc);
        if (rc) { pthread_mutex_unlock(&pool->mutex); return -EBUSY; }
        pool->address = NULL;
    }
    pool->log("gpud staging SDK release begin thread=%p physical=0x%llx size=%zu", (void *)(uintptr_t)pthread_self(), (unsigned long long)pool->physical, pool->length);
    rc = sceKernelReleaseDirectMemory(pool->physical, pool->length);
    pool->log("gpud staging SDK release end thread=%p rc=0x%x", (void *)(uintptr_t)pthread_self(), rc);
    if (!rc) {
        pool->length = pool->free_bytes = 0;
        pool->first = pool->unused = pool->recycled = 0;
        pool->physical = 0;
    }
    pthread_mutex_unlock(&pool->mutex);
    return rc ? -EIO : 0;
}
#endif
