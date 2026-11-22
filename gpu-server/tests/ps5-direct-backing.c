/* PS5 allocation policy test: fake the SDK, never allocate 66 MiB on the host.
 * cc -std=c11 -Wall -Wextra -Werror -o build/gpud/ps5-direct-test \
 *    gpu-server/tests/ps5-direct-backing.c && build/gpud/ps5-direct-test */
#include "../vtest/ps5_direct_backing.h"
#include <stdbool.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

struct fake_allocation {
    int64_t physical;
    size_t length;
    bool active, mapped;
    char bytes[4096];
};
static struct fake_allocation allocations[4];
static int alloc_calls, map_calls, unmap_calls, release_calls;
static int fail_alloc, fail_map, fail_unmap, fail_release;
static size_t largest_available = 128u << 20;

int64_t sceKernelGetDirectMemorySize(void) { return INT64_C(12) << 30; }
int sceKernelAvailableDirectMemorySize(int64_t begin, int64_t end, size_t align,
                                       int64_t *physical, size_t *available)
{
    assert(begin == 0 && end == (INT64_C(12) << 30));
    assert(align == PS5WL_DIRECT_BACKING_ALIGN);
    *physical = INT64_C(0x4000000);
    *available = largest_available;
    return 0;
}
int sceKernelAllocateDirectMemory(int64_t begin, int64_t end, size_t length,
                                   size_t align, int type, int64_t *physical)
{
    assert(begin == 0 && end == (INT64_C(12) << 30));
    assert(align == PS5WL_DIRECT_BACKING_ALIGN);
    assert((length & (align - 1)) == 0);
    assert(type == PS5WL_DIRECT_BACKING_TYPE);
    alloc_calls++;
    if (fail_alloc) return -12;
    for (unsigned i = 0; i < 4; i++) {
        if (!allocations[i].active) {
            allocations[i].physical = INT64_C(0x4000000) + ((int64_t)i << 29);
            allocations[i].length = length;
            allocations[i].active = true;
            *physical = allocations[i].physical;
            return 0;
        }
    }
    return -12;
}
static struct fake_allocation *slot(int64_t physical)
{
    for (unsigned i = 0; i < 4; i++)
        if (allocations[i].active && allocations[i].physical == physical)
            return &allocations[i];
    assert(0 && "invalid direct-memory physical address");
    return NULL;
}
int sceKernelMapDirectMemory(void **address, size_t length, int protection,
                             int flags, intptr_t physical, size_t align)
{
    map_calls++;
    assert(protection == PS5WL_DIRECT_BACKING_PROT && flags == 0);
    assert(align == PS5WL_DIRECT_BACKING_ALIGN);
    struct fake_allocation *a = slot(physical);
    assert(length == a->length && !a->mapped);
    if (fail_map) return -12;
    a->mapped = true;
    *address = a->bytes;
    return 0;
}
int sceKernelMunmap(void *address, size_t length)
{
    unmap_calls++;
    for (unsigned i = 0; i < 4; i++) {
        struct fake_allocation *a = &allocations[i];
        if (a->active && a->bytes == address) {
            assert(a->mapped && a->length == length);
            if (fail_unmap) return -5;
            a->mapped = false;
            return 0;
        }
    }
    assert(0 && "unmapping unknown direct-memory view");
    return -5;
}
int sceKernelReleaseDirectMemory(intptr_t physical, size_t length)
{
    release_calls++;
    struct fake_allocation *a = slot(physical);
    assert(a->length == length && !a->mapped);
    if (fail_release) return -5;
    a->active = false;
    return 0;
}

int main(void)
{
    struct ps5wl_direct_backing backing = {0}, second = {0};
    size_t largest = 0;
    int sdk_rc = 0;
    const char *stage = NULL;
    /* 63.3 MiB was refused by the PS5 flexible mmap budget; the direct
     * allocation needs 64 MiB, not a 63.3-MiB anonymous region. */
    assert(ps5wl_direct_backing_alloc(&backing, 66355200, &largest, &sdk_rc, &stage) == 0);
    assert(backing.length == (64u << 20) && backing.address &&
           largest == (128u << 20) && sdk_rc == 0 && !strcmp(stage, "ok"));
    assert(alloc_calls == 1 && map_calls == 1);
    assert(ps5wl_direct_backing_alloc(&backing, 16384, &largest, &sdk_rc, &stage) == EINVAL);
    assert(alloc_calls == 1);
    assert(ps5wl_direct_backing_alloc(&second, 1, &largest, &sdk_rc, &stage) == 0);
    assert(second.length == PS5WL_DIRECT_BACKING_ALIGN && second.address != backing.address);

    fail_unmap = 1;
    assert(ps5wl_direct_backing_free(&backing) == -5);
    assert(backing.address && backing.length && release_calls == 0);
    fail_unmap = 0;
    assert(ps5wl_direct_backing_free(&backing) == 0);
    assert(!backing.address && !backing.length && release_calls == 1);
    fail_release = 1;
    assert(ps5wl_direct_backing_free(&second) == -5);
    assert(!second.address && second.length && release_calls == 2);
    fail_release = 0;
    assert(ps5wl_direct_backing_free(&second) == 0);
    assert(!second.length && release_calls == 3);

    largest_available = PS5WL_DIRECT_BACKING_ALIGN - 1;
    int prior_alloc = alloc_calls;
    assert(ps5wl_direct_backing_alloc(&backing, 1, &largest, &sdk_rc, &stage) == ENOMEM);
    assert(!strcmp(stage, "direct-query") && alloc_calls == prior_alloc &&
           largest == PS5WL_DIRECT_BACKING_ALIGN - 1);
    largest_available = 128u << 20;
    fail_alloc = 1;
    assert(ps5wl_direct_backing_alloc(&backing, 1, &largest, &sdk_rc, &stage) == ENOMEM);
    assert(!strcmp(stage, "direct-alloc") && sdk_rc == -12 && !backing.length);
    fail_alloc = 0;
    fail_map = 1;
    int prior_release = release_calls;
    assert(ps5wl_direct_backing_alloc(&backing, 1, &largest, &sdk_rc, &stage) == ENOMEM);
    assert(!strcmp(stage, "direct-map") && sdk_rc == -12 && !backing.length &&
           release_calls == prior_release + 1);
    fail_map = 0;
    puts("PS5_DIRECT_BACKING_RESULT PASS: measured pool, 66MB direct view, unmap safety, no anonymous mapping");
    return 0;
}
