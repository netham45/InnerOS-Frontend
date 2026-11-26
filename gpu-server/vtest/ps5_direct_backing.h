/* Stable CPU-writable virgl iov storage on the PS5 foreground app.
 * Private anonymous mappings charge the app's small flexible-memory budget;
 * the GPU server must use the same 2 MiB-aligned direct pool as VideoOut.
 * Keep the physical allocation until after vrend detaches its iov. */
#ifndef PS5WL_GPUD_PS5_DIRECT_BACKING_H
#define PS5WL_GPUD_PS5_DIRECT_BACKING_H

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#define PS5WL_DIRECT_BACKING_ALIGN (2u * 1024u * 1024u)
#define PS5WL_DIRECT_BACKING_TYPE 12  /* CPU-writable direct memory, VideoOut's proven type */
#define PS5WL_DIRECT_BACKING_PROT 0x33 /* CPU read/write, VideoOut's proven protection */

int64_t sceKernelGetDirectMemorySize(void);
int sceKernelAvailableDirectMemorySize(int64_t, int64_t, size_t, int64_t *, size_t *);
int sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t *);
int sceKernelMapDirectMemory(void **, size_t, int, int, intptr_t, size_t);
int sceKernelMunmap(void *, size_t);
int sceKernelReleaseDirectMemory(intptr_t, size_t);

struct ps5wl_direct_backing {
    void *address;
    int64_t physical;
    size_t length;
};

/* The SDK's rc is not a POSIX errno; callers log it separately, returning
 * ENOMEM to the guest only on genuine pool/allocate/map refusal. The query
 * reports the largest presently allocatable contiguous direct run. */
static int ps5wl_direct_backing_alloc(struct ps5wl_direct_backing *out, size_t bytes,
                                     size_t *largest, int *sdk_rc, const char **stage)
{
    const size_t align = PS5WL_DIRECT_BACKING_ALIGN;
    int64_t pool = sceKernelGetDirectMemorySize();
    int64_t start = 0;
    size_t available = 0;
    *sdk_rc = 0;
    *largest = 0;
    *stage = "direct-size";
    if (!bytes || bytes > SIZE_MAX - (align - 1) || out->length)
        return EINVAL;
    size_t length = (bytes + align - 1) & ~(align - 1);
    if (pool <= 0) return ENOMEM;
    *stage = "direct-query";
    int rc = sceKernelAvailableDirectMemorySize(0, pool, align, &start, &available);
    *sdk_rc = rc;
    if (rc) return ENOMEM;
    *largest = available;
    if (available < length) return ENOMEM;
    int64_t physical = 0;
    *stage = "direct-alloc";
    rc = sceKernelAllocateDirectMemory(0, pool, length, align,
                                       PS5WL_DIRECT_BACKING_TYPE, &physical);
    *sdk_rc = rc;
    if (rc) return ENOMEM;
    out->physical = physical;
    out->length = length;
    void *address = NULL;
    *stage = "direct-map";
    rc = sceKernelMapDirectMemory(&address, length, PS5WL_DIRECT_BACKING_PROT,
                                  0, physical, align);
    *sdk_rc = rc;
    if (rc) {
        /* Never release pages still mapped. If release itself fails, retain
         * the descriptor so the owner can retry during resource teardown. */
        if (!sceKernelReleaseDirectMemory(physical, length)) {
            out->physical = 0;
            out->length = 0;
        }
        return ENOMEM;
    }
    out->address = address;
    *stage = "ok";
    return 0;
}

/* On unmap failure the direct allocation MUST stay owned: freeing it would
 * hand a live renderer mapping to another consumer. Failure is logged by the
 * owning GPU resource; a later detach may retry. */
static int ps5wl_direct_backing_free(struct ps5wl_direct_backing *backing)
{
    if (!backing->length) return 0;
    if (backing->address) {
        int rc = sceKernelMunmap(backing->address, backing->length);
        if (rc) return rc;
        backing->address = NULL;
    }
    int rc = sceKernelReleaseDirectMemory(backing->physical, backing->length);
    if (rc) return rc;
    *backing = (struct ps5wl_direct_backing){0};
    return 0;
}
#endif
