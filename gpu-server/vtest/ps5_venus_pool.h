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

struct ps5wl_venus_block {
    size_t offset, span;
    size_t prev, next;
    uintptr_t serial;
    bool used;
};

static struct {
    pthread_mutex_t mutex;
    void (*log)(const char *, ...);
    void *address;
    int64_t physical;
    size_t length, free_bytes;
    size_t first, unused, recycled, node_count;
    struct ps5wl_venus_block *blocks;
    uint64_t handle;
    uintptr_t next_serial;
} ps5wl_venus_pool = { .mutex = PTHREAD_MUTEX_INITIALIZER };

static size_t ps5wl_venus_largest_locked(void)
{
    size_t largest = 0;
    for (size_t i = ps5wl_venus_pool.first; i; i = ps5wl_venus_pool.blocks[i].next)
        if (!ps5wl_venus_pool.blocks[i].used && ps5wl_venus_pool.blocks[i].span > largest)
            largest = ps5wl_venus_pool.blocks[i].span;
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
    if (ps5wl_venus_pool.address) {
        rc = sceKernelMunmap(ps5wl_venus_pool.address, ps5wl_venus_pool.length);
        ps5wl_venus_pool.log("venus direct SDK unmap va=%p size=%zu rc=0x%x",
                             ps5wl_venus_pool.address, ps5wl_venus_pool.length, rc);
        if (rc) return -EBUSY;
        ps5wl_venus_pool.address = NULL;
    }
    rc = sceKernelReleaseDirectMemory(ps5wl_venus_pool.physical, ps5wl_venus_pool.length);
    ps5wl_venus_pool.log("venus direct SDK release pa=0x%llx size=%zu rc=0x%x",
                         (unsigned long long)ps5wl_venus_pool.physical, ps5wl_venus_pool.length, rc);
    if (rc) return -EIO;
    free(ps5wl_venus_pool.blocks);
    ps5wl_venus_pool.blocks = NULL;
    ps5wl_venus_pool.log = NULL;
    ps5wl_venus_pool.physical = 0;
    ps5wl_venus_pool.length = ps5wl_venus_pool.free_bytes = 0;
    ps5wl_venus_pool.first = ps5wl_venus_pool.unused = 0;
    ps5wl_venus_pool.recycled = ps5wl_venus_pool.node_count = 0;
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
    if (ps5wl_venus_pool.length) {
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
    if (pages > (SIZE_MAX / sizeof(*ps5wl_venus_pool.blocks) - 2) / 2)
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
    ps5wl_venus_pool.physical = physical;
    ps5wl_venus_pool.length = length;
    ps5wl_venus_pool.blocks = blocks;
    ps5wl_venus_pool.node_count = nodes;
    if (physical != selected || (physical & (PS5WL_VENUS_LEAF - 1))) goto bad_reservation;
    void *mapping = NULL;
    rc = sceKernelMapDirectMemory(&mapping, length, 0x03, 0,
                                  physical, PS5WL_VENUS_LEAF);
    log("venus direct SDK map pa=0x%llx size=%zu prot=0x03 flags=0 rc=0x%x va=%p",
        (unsigned long long)physical, length, rc, mapping);
    if (mapping) ps5wl_venus_pool.address = mapping;
    if (rc || !mapping || ((uintptr_t)mapping & (PS5WL_VENUS_LEAF - 1)))
        goto bad_reservation;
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
    ps5wl_venus_pool.free_bytes = length;
    ps5wl_venus_pool.first = 1;
    ps5wl_venus_pool.unused = 2;
    blocks[1].span = length;
    log("venus direct reserved site=%s pa=0x%llx va=%p capacity=%zu retained_low=%zu guest_donation=%zu",
        high ? "top" : "low", (unsigned long long)physical, mapping, length,
        remaining, guest_donation_bytes);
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
    int rc = ps5wl_venus_pool.first ? 0 : -ENODEV;
    if (!rc) { *address = ps5wl_venus_pool.address; *length = ps5wl_venus_pool.length; }
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    return rc;
}

int ps5wl_venus_register(uint64_t pool_handle)
{
    if (!pool_handle) return -EINVAL;
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    int rc = !ps5wl_venus_pool.first ? -ENODEV :
             ps5wl_venus_pool.handle ? -EBUSY : 0;
    if (!rc) {
        ps5wl_venus_pool.handle = pool_handle;
        ps5wl_venus_pool.log("venus direct registered handle=0x%llx capacity=%zu",
                             (unsigned long long)pool_handle, ps5wl_venus_pool.length);
    }
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    return rc;
}

int ps5wl_venus_unregister(uint64_t pool_handle)
{
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    int rc = !pool_handle || pool_handle != ps5wl_venus_pool.handle ? -EINVAL :
             ps5wl_venus_pool.free_bytes != ps5wl_venus_pool.length ? -EBUSY : 0;
    if (!rc) {
        ps5wl_venus_pool.log("venus direct unregistered handle=0x%llx",
                             (unsigned long long)pool_handle);
        ps5wl_venus_pool.handle = 0;
    }
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    return rc;
}

int ps5wl_venus_ready(void)
{
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    int ready = ps5wl_venus_pool.first && ps5wl_venus_pool.handle != 0;
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    return ready;
}

int ps5wl_venus_capacity(size_t *length, size_t *free_bytes)
{
    if (!length || !free_bytes) return -EINVAL;
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    int rc = ps5wl_venus_pool.first ? 0 : -ENODEV;
    if (!rc) { *length = ps5wl_venus_pool.length; *free_bytes = ps5wl_venus_pool.free_bytes; }
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    return rc;
}

int ps5wl_venus_alloc(size_t bytes, size_t alignment, struct ps5wl_venus_allocation *out)
{
    if (!out || out->address || !bytes || !alignment || (alignment & (alignment - 1)))
        return -EINVAL;
    if (alignment < PS5WL_VENUS_GRANULE) alignment = PS5WL_VENUS_GRANULE;
    if (bytes > SIZE_MAX - (PS5WL_VENUS_GRANULE - 1)) return -ENOMEM;
    size_t span = (bytes + PS5WL_VENUS_GRANULE - 1) & ~(size_t)(PS5WL_VENUS_GRANULE - 1);
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    if (!ps5wl_venus_pool.handle || !ps5wl_venus_pool.first) {
        pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
        return -ENODEV;
    }
    size_t choice = 0, offset = 0;
    if (span <= ps5wl_venus_pool.free_bytes && ps5wl_venus_pool.next_serial != UINTPTR_MAX)
        for (size_t i = ps5wl_venus_pool.first; i; i = ps5wl_venus_pool.blocks[i].next) {
            struct ps5wl_venus_block *b = &ps5wl_venus_pool.blocks[i];
            if (b->used || b->offset > SIZE_MAX - (alignment - 1)) continue;
            size_t aligned = (b->offset + alignment - 1) & ~(alignment - 1);
            if (aligned - b->offset > b->span || span > b->span - (aligned - b->offset))
                continue;
            size_t extra = (aligned != b->offset) +
                           (span < b->span - (aligned - b->offset));
            size_t available_nodes = ps5wl_venus_pool.node_count - ps5wl_venus_pool.unused;
            for (size_t n = ps5wl_venus_pool.recycled; n && available_nodes < extra;
                 n = ps5wl_venus_pool.blocks[n].next)
                available_nodes++;
            if (extra > available_nodes) continue;
            choice = i;
            offset = aligned;
            break;
        }
    if (choice) {
        struct ps5wl_venus_block *b = &ps5wl_venus_pool.blocks[choice];
        size_t prefix = offset - b->offset, suffix = b->span - prefix - span;
        if (prefix) {
            size_t n;
            if (ps5wl_venus_pool.recycled) {
                n = ps5wl_venus_pool.recycled;
                ps5wl_venus_pool.recycled = ps5wl_venus_pool.blocks[n].next;
            } else n = ps5wl_venus_pool.unused++;
            ps5wl_venus_pool.blocks[n] = (struct ps5wl_venus_block){
                .offset = offset, .span = b->span - prefix, .prev = choice, .next = b->next
            };
            if (b->next) ps5wl_venus_pool.blocks[b->next].prev = n;
            b->span = prefix;
            b->next = n;
            choice = n;
            b = &ps5wl_venus_pool.blocks[n];
        }
        if (suffix) {
            size_t n;
            if (ps5wl_venus_pool.recycled) {
                n = ps5wl_venus_pool.recycled;
                ps5wl_venus_pool.recycled = ps5wl_venus_pool.blocks[n].next;
            } else n = ps5wl_venus_pool.unused++;
            ps5wl_venus_pool.blocks[n] = (struct ps5wl_venus_block){
                .offset = offset + span, .span = suffix, .prev = choice, .next = b->next
            };
            if (b->next) ps5wl_venus_pool.blocks[b->next].prev = n;
            b->next = n;
            b->span = span;
        }
        b->used = true;
        b->serial = ++ps5wl_venus_pool.next_serial;
        ps5wl_venus_pool.free_bytes -= span;
        *out = (struct ps5wl_venus_allocation){
            .address = (char *)ps5wl_venus_pool.address + offset,
            .span = span, .offset = offset,
            .pool_handle = ps5wl_venus_pool.handle, .allocation_id = b->serial,
            .physical = (uint64_t)ps5wl_venus_pool.physical + offset
        };
    }
    /* Per-blob success/free logging would flood ps5log under Mesa buffer
     * churn; the 15 s pool summary reports occupancy. Keep refusals. */
    if (!choice)
        ps5wl_venus_pool.log("venus direct alloc refused requested=%zu alignment=%zu free=%zu largest=%zu",
                             bytes, alignment, ps5wl_venus_pool.free_bytes,
                             ps5wl_venus_largest_locked());
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    return choice ? 0 : -ENOMEM;
}

void ps5wl_venus_free(struct ps5wl_venus_allocation *allocation)
{
    if (!allocation || !allocation->address) return;
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    size_t i = ps5wl_venus_pool.first;
    for (; i; i = ps5wl_venus_pool.blocks[i].next)
        if (ps5wl_venus_pool.blocks[i].used &&
            ps5wl_venus_pool.blocks[i].serial == allocation->allocation_id)
            break;
    if (!i || allocation->pool_handle != ps5wl_venus_pool.handle ||
        allocation->address != (char *)ps5wl_venus_pool.address + ps5wl_venus_pool.blocks[i].offset ||
        allocation->offset != ps5wl_venus_pool.blocks[i].offset ||
        allocation->span != ps5wl_venus_pool.blocks[i].span) {
        if (ps5wl_venus_pool.log)
            ps5wl_venus_pool.log("venus direct free refused stale id=%llu offset=%llu span=%zu",
                                 (unsigned long long)allocation->allocation_id,
                                 (unsigned long long)allocation->offset, allocation->span);
        pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
        return;
    }
    struct ps5wl_venus_block *b = &ps5wl_venus_pool.blocks[i];
    b->used = false;
    ps5wl_venus_pool.free_bytes += b->span;
    if (b->prev && !ps5wl_venus_pool.blocks[b->prev].used) {
        size_t prev = b->prev;
        struct ps5wl_venus_block *p = &ps5wl_venus_pool.blocks[prev];
        p->span += b->span;
        p->next = b->next;
        if (b->next) ps5wl_venus_pool.blocks[b->next].prev = prev;
        b->next = ps5wl_venus_pool.recycled;
        ps5wl_venus_pool.recycled = i;
        i = prev;
        b = p;
    }
    if (b->next && !ps5wl_venus_pool.blocks[b->next].used) {
        size_t next = b->next;
        struct ps5wl_venus_block *n = &ps5wl_venus_pool.blocks[next];
        b->span += n->span;
        b->next = n->next;
        if (b->next) ps5wl_venus_pool.blocks[b->next].prev = i;
        n->next = ps5wl_venus_pool.recycled;
        ps5wl_venus_pool.recycled = next;
    }
    *allocation = (struct ps5wl_venus_allocation){0};
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
}

/* Virgl can borrow unused Venus physical pages when its separate low pool
 * and bounded anonymous staging are full. The pool is mapped before guest
 * BOOT: no SDK direct-memory calls or extra page-table mappings occur on
 * vtest workers. A slice is already covered by VENUS_POOL's physical charge;
 * VENUS_SLICE records ownership without charging those pages twice. */
static int ps5wl_venus_staging_alloc(size_t bytes,
                                     struct ps5wl_venus_allocation *out)
{
    if (!bytes || bytes > SIZE_MAX - (PS5WL_VENUS_GRANULE - 1))
        return -ENOMEM;
    size_t span = (bytes + PS5WL_VENUS_GRANULE - 1) &
                  ~(size_t)(PS5WL_VENUS_GRANULE - 1);
    int rc = ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_SLICE, span);
    if (rc) return rc;
    rc = ps5wl_venus_alloc(bytes, PS5WL_VENUS_GRANULE, out);
    if (rc) ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SLICE, span);
    return rc;
}

static void ps5wl_venus_staging_free(struct ps5wl_venus_allocation *allocation)
{
    if (!allocation || !allocation->address) return;
    size_t span = allocation->span;
    ps5wl_venus_free(allocation);
    /* A stale/refused free keeps the slice and its budget charged. */
    if (!allocation->address)
        ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SLICE, span);
}

int ps5wl_venus_release(bool guest_halted)
{
    if (!guest_halted) return -EBUSY;
    pthread_mutex_lock(&ps5wl_venus_pool.mutex);
    if (!ps5wl_venus_pool.length) {
        pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
        return 0;
    }
    if (ps5wl_venus_pool.handle ||
        (ps5wl_venus_pool.first && ps5wl_venus_pool.free_bytes != ps5wl_venus_pool.length)) {
        ps5wl_venus_pool.log("venus direct release refused handle=0x%llx live=%zu",
                             (unsigned long long)ps5wl_venus_pool.handle,
                             ps5wl_venus_pool.length - ps5wl_venus_pool.free_bytes);
        pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
        return -EBUSY;
    }
    int rc = ps5wl_venus_unmap_release_locked();
    pthread_mutex_unlock(&ps5wl_venus_pool.mutex);
    return rc;
}
#endif
