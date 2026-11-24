/* Host-only fake SDK for the PS5 Venus direct physical pool.
 * Parent verification: cc -std=c11 -Wall -Wextra -Werror -pthread
 *   gpu-server/tests/ps5-venus-pool.c -o ~/lkl-kernel/build/winevenus-r4s4l-venus-pool-test && ~/lkl-kernel/build/winevenus-r4s4l-venus-pool-test
 */
#define _POSIX_C_SOURCE 200809L
#include "../vtest/ps5_venus_pool.h"
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define MIB (1024u * 1024u)
#define GIB (UINT64_C(1024) * 1024 * 1024)

static pthread_t owner;
static size_t low_available = 992u * MIB;
static size_t upper_available = 11u * GIB;
static size_t allocated;
static int64_t physical;
static void *mapped;
static unsigned queries, sdk_allocs, sdk_maps, sdk_unmaps, sdk_releases;
static int fail_map, fail_unmap, fail_release, fail_mprotect;
static unsigned sdk_mprotects;
static unsigned log_exhaustions;

/* Without ops the pool is one fixed chunk: it never charges or releases the budget (growth is ps5-venus-grow.c). */
int ps5wl_gpu_budget_reserve(unsigned kind, uint64_t bytes)
{
    (void)kind; (void)bytes;
    abort();
}

void ps5wl_gpu_budget_release(unsigned kind, uint64_t bytes)
{
    (void)kind; (void)bytes;
    abort();
}

static void test_log(const char *format, ...)
{
    if (strstr(format, "venus direct alloc refused"))
        log_exhaustions++;
}

int64_t sceKernelGetDirectMemorySize(void) { return 12 * (int64_t)GIB; }

int32_t sceKernelAvailableDirectMemorySize(int64_t begin, int64_t end, size_t align,
                                            int64_t *start, size_t *available)
{
    assert(pthread_equal(pthread_self(), owner));
    queries++;
    if (begin == 0) {
        assert(end == PS5WL_VENUS_LOW_END && align == PS5WL_VENUS_LEAF);
        *start = 0;
        *available = low_available - (allocated && physical < end ? allocated : 0);
    } else {
        assert(begin >= PS5WL_VENUS_LOW_END && end == 12 * (int64_t)GIB);
        assert(align == PS5WL_VENUS_GUEST_LEAF || align == PS5WL_VENUS_LEAF);
        *start = begin;
        *available = (size_t)(end - begin) < upper_available ?
                     (size_t)(end - begin) : upper_available;
        if (allocated && physical >= begin && physical < end)
            *available = (size_t)(physical - begin);
    }
    return 0;
}

int32_t sceKernelAllocateDirectMemory(int64_t begin, int64_t end, size_t bytes,
                                       size_t align, int type, int64_t *out)
{
    assert(pthread_equal(pthread_self(), owner));
    assert(!allocated && !mapped && type == 12 && align == PS5WL_VENUS_LEAF);
    assert(begin == end - (int64_t)bytes);
    if (begin < PS5WL_VENUS_LOW_END) {
        assert((size_t)end == low_available);
        assert(bytes <= low_available - PS5WL_VENUS_RADV_FLOOR - PS5WL_VENUS_VIDEO_MARGIN);
    } else {
        assert(end == 12 * (int64_t)GIB && begin >= 10 * (int64_t)GIB);
    }
    sdk_allocs++;
    physical = begin;
    allocated = bytes;
    *out = physical;
    return 0;
}

int32_t sceKernelMapDirectMemory(void **out, size_t bytes, int prot, int flags,
                                 int64_t start, size_t align)
{
    assert(pthread_equal(pthread_self(), owner));
    assert(allocated == bytes && start == physical && prot == 0x03);
    assert(flags == 0 && align == PS5WL_VENUS_LEAF && !mapped);
    sdk_maps++;
    if (fail_map) return -1;
    assert(!posix_memalign(&mapped, align, bytes));
    *out = mapped;
    return 0;
}

int32_t sceKernelMunmap(void *address, size_t bytes)
{
    assert(pthread_equal(pthread_self(), owner));
    assert(address == mapped && bytes == allocated);
    sdk_unmaps++;
    if (fail_unmap) return -1;
    free(mapped);
    mapped = NULL;
    return 0;
}

/* The pool takes GPU access for a whole chunk once, right after mapping it (ps5wl_venus_grant_gpu); a refusal leaves the chunk CPU-only. */
int32_t sceKernelMprotect(void *address, size_t bytes, int prot)
{
    assert(pthread_equal(pthread_self(), owner));
    assert(address == mapped && bytes == allocated && prot == PS5WL_VENUS_GPU_PROT);
    sdk_mprotects++;
    return fail_mprotect ? -1 : 0;
}

int32_t sceKernelReleaseDirectMemory(int64_t start, size_t bytes)
{
    assert(pthread_equal(pthread_self(), owner));
    assert(start == physical && bytes == allocated && !mapped);
    sdk_releases++;
    if (fail_release) return -1;
    physical = 0;
    allocated = 0;
    return 0;
}
static void *worker(void *opaque)
{
    size_t align = (uintptr_t)opaque;
    for (unsigned i = 0; i < 200; i++) {
        struct ps5wl_venus_allocation a = {0};
        assert(!ps5wl_venus_alloc(PS5WL_VENUS_GRANULE + i, align, &a));
        assert(a.physical == (uint64_t)physical + a.offset);
        assert(!(a.offset & (align - 1)) && !(a.span & (PS5WL_VENUS_GRANULE - 1)));
        assert(a.pool_handle == 0x1234);
        memset(a.address, 0x79, a.span);
        ps5wl_venus_free(&a);
        assert(!a.address && !a.allocation_id);
    }
    return NULL;
}

int main(void)
{
    owner = pthread_self();
    assert(!ps5wl_venus_ready());
    assert(ps5wl_venus_prepare(64 * MIB, 11 * GIB, test_log) == 0);
    size_t length = 0, free_bytes = 0;
    void *base = NULL;
    assert(!ps5wl_venus_mapping(&base, &length) && base == mapped && length == 64 * MIB);
    assert(!ps5wl_venus_capacity(&length, &free_bytes) && free_bytes == length);
    assert(!ps5wl_venus_ready());
    assert(sdk_mprotects == 1);                       /* one grant for the chunk, none per allocation */
    assert(ps5wl_venus_gpu_granted(base, length) && ps5wl_venus_gpu_granted((char *)base + length - 1, 1));
    assert(!ps5wl_venus_gpu_granted((char *)base + length, 1) && !ps5wl_venus_gpu_granted(&length, 1) && !ps5wl_venus_gpu_granted(base, length + 1));
    struct ps5wl_venus_allocation a = {0}, b = {0}, c = {0}, d = {0};
    assert(ps5wl_venus_alloc(1, 1, &a) == -ENODEV);
    assert(ps5wl_venus_register(0) == -EINVAL);
    assert(!ps5wl_venus_register(0x1234) && ps5wl_venus_ready());
    assert(ps5wl_venus_register(0x4321) == -EBUSY);
    const unsigned stable_queries = queries, stable_allocs = sdk_allocs;
    const unsigned stable_maps = sdk_maps, stable_unmaps = sdk_unmaps;
    const unsigned stable_releases = sdk_releases;
    assert(!ps5wl_venus_alloc(PS5WL_VENUS_GRANULE, 1, &a));
    assert(a.address == base && a.offset == 0 && a.span == PS5WL_VENUS_GRANULE);
    assert(a.pool_handle == 0x1234 && a.allocation_id);
    assert(!ps5wl_venus_alloc(1, 4 * PS5WL_VENUS_GRANULE, &b));
    assert(b.offset == 4 * PS5WL_VENUS_GRANULE && b.address == (char *)base + b.offset);
    assert(!ps5wl_venus_alloc(PS5WL_VENUS_GRANULE, 1, &c));
    assert(c.offset == PS5WL_VENUS_GRANULE);
    assert(!ps5wl_venus_alloc(length - 5 * PS5WL_VENUS_GRANULE, 1, &d));
    assert(d.offset == 5 * PS5WL_VENUS_GRANULE);
    struct ps5wl_venus_allocation impossible = {0};
    assert(!ps5wl_venus_alloc(2 * PS5WL_VENUS_GRANULE, 1, &impossible));
    assert(impossible.offset == 2 * PS5WL_VENUS_GRANULE);
    assert(ps5wl_venus_alloc(1, 1, &a) == -EINVAL); /* occupied output */
    uint64_t phys_of = 0;
    assert(!ps5wl_venus_physical_of(c.address, c.span, &phys_of) && phys_of == c.physical);
    assert(!ps5wl_venus_physical_of((char *)c.address + PS5WL_VENUS_GRANULE, 1, &phys_of) && phys_of == c.physical + PS5WL_VENUS_GRANULE);
    assert(ps5wl_venus_physical_of((char *)c.address + length, 1, &phys_of) == -ENOENT);   /* past the chunk */
    assert(ps5wl_venus_physical_of(&phys_of, 1, &phys_of) == -ENOENT);                      /* not pool memory */
    assert(sdk_mprotects == 1);                       /* allocations and frees never grant again */
    struct ps5wl_venus_allocation exhausted = {0};
    assert(ps5wl_venus_alloc(1, 1, &exhausted) == -ENOMEM);
    ps5wl_venus_free(&impossible);
    assert(log_exhaustions >= 1);
    assert(ps5wl_venus_release(true) == -EBUSY);
    assert(ps5wl_venus_unregister(0x1234) == -EBUSY);
    struct ps5wl_venus_allocation stale = b;
    ps5wl_venus_free(&b);
    assert(!ps5wl_venus_alloc(PS5WL_VENUS_GRANULE, 1, &b));
    assert(b.offset == 2 * PS5WL_VENUS_GRANULE); /* first-fit fills hole */
    ps5wl_venus_free(&stale);
    assert(!ps5wl_venus_capacity(&length, &free_bytes) && free_bytes == 2 * PS5WL_VENUS_GRANULE);
    ps5wl_venus_free(&a);
    ps5wl_venus_free(&b);
    ps5wl_venus_free(&c);
    ps5wl_venus_free(&d);
    assert(!ps5wl_venus_capacity(&length, &free_bytes) && free_bytes == length);
    assert(!ps5wl_venus_alloc(length, PS5WL_VENUS_GRANULE, &a));
    ps5wl_venus_free(&a); /* all fragments coalesced */
    pthread_t threads[4];
    for (unsigned i = 0; i < 4; i++)
        assert(!pthread_create(&threads[i], NULL, worker,
                               (void *)(uintptr_t)(PS5WL_VENUS_GRANULE << i)));
    for (unsigned i = 0; i < 4; i++) assert(!pthread_join(threads[i], NULL));
    assert(queries == stable_queries && sdk_allocs == stable_allocs && sdk_maps == stable_maps);
    assert(sdk_unmaps == stable_unmaps && sdk_releases == stable_releases);
    assert(ps5wl_venus_release(false) == -EBUSY);
    assert(ps5wl_venus_release(true) == -EBUSY); /* export still registered */
    assert(ps5wl_venus_unregister(0x4321) == -EINVAL);
    assert(!ps5wl_venus_unregister(0x1234) && !ps5wl_venus_ready());
    fail_unmap = 1;
    assert(ps5wl_venus_release(true) == -EBUSY && mapped && allocated);
    fail_unmap = 0;
    fail_release = 1;
    assert(ps5wl_venus_release(true) == -EIO && !mapped && allocated);
    fail_release = 0;
    assert(!ps5wl_venus_release(true) && !allocated && !ps5wl_venus_ready());
    assert(ps5wl_venus_capacity(&length, &free_bytes) == -ENODEV);
    assert(sdk_unmaps == stable_unmaps + 2 && sdk_releases == stable_releases + 2);

    /* Preserve both guest's 11 whole GiB and low RADV/VideoOut floor. */
    upper_available = 10 * GIB;
    assert(ps5wl_venus_prepare(128 * MIB, 11 * GIB, test_log) == -ENOMEM);
    assert(!allocated && !mapped);
    upper_available = 11 * GIB;
    low_available = PS5WL_VENUS_RADV_FLOOR + PS5WL_VENUS_VIDEO_MARGIN;
    assert(ps5wl_venus_prepare(128 * MIB, 11 * GIB, test_log) == -ENOMEM);
    low_available += 2 * PS5WL_VENUS_LEAF;
    assert(!ps5wl_venus_prepare(128 * MIB, 11 * GIB, test_log));
    assert(!ps5wl_venus_mapping(&base, &length) && length == 2 * PS5WL_VENUS_LEAF);
    assert(!ps5wl_venus_register(0x5678));
    struct ps5wl_venus_allocation fragments[4] = {0};
    for (unsigned i = 0; i < 4; i++)
        assert(!ps5wl_venus_alloc(MIB, PS5WL_VENUS_GRANULE, &fragments[i]));
    ps5wl_venus_free(&fragments[0]);
    ps5wl_venus_free(&fragments[2]);
    assert(!ps5wl_venus_capacity(&length, &free_bytes) && free_bytes == 2 * MIB);
    struct ps5wl_venus_allocation fragmented = {0};
    assert(ps5wl_venus_alloc(2 * MIB, PS5WL_VENUS_GRANULE, &fragmented) == -ENOMEM);
    ps5wl_venus_free(&fragments[1]);
    ps5wl_venus_free(&fragments[3]);
    assert(!ps5wl_venus_unregister(0x5678));
    assert(!ps5wl_venus_release(true)); /* startup without BOOT; export removed */

    /* A map failure releases the reservation before reporting startup failure. */
    low_available = 992 * MIB;
    fail_map = 1;
    assert(ps5wl_venus_prepare(64 * MIB, 11 * GIB, test_log) == -ENOMEM);
    assert(!allocated && !mapped && !ps5wl_venus_ready());
    fail_map = 0;
    assert(!ps5wl_venus_prepare(64 * MIB, 11 * GIB, test_log));
    assert(!ps5wl_venus_release(true));
    /* a refused grant is not an error: the chunk works and reports no grant, so every import grants its own range */
    fail_mprotect = 1;
    const unsigned grants0 = sdk_mprotects;
    assert(!ps5wl_venus_prepare(64 * MIB, 11 * GIB, test_log));
    assert(sdk_mprotects == grants0 + 1);
    assert(!ps5wl_venus_gpu_granted(mapped, 64 * MIB));
    assert(!ps5wl_venus_release(true));
    fail_mprotect = 0;
    /* 8 GiB donor: reserve 512 MiB at the exact TOP, leaving the full
     * [1,9) GiB guest and [9,11.5) GiB host run. The 512 MiB host map is
     * sparse; this test touches only 32 MiB for 2048 16 KiB blobs. */
    assert(!ps5wl_venus_prepare(512 * MIB, 8 * GIB, test_log));
    assert(physical == 12 * (int64_t)GIB - 512 * MIB);
    assert(!ps5wl_venus_register(0x89ab));
    /* GravityMark first allocates a small control blob and three 32 MiB
     * HOST_VISIBLE buffers. A registered 512 MiB pool must serve all four;
     * an absent export was the native N regression (every request fell back
     * to flexible SHM and exhausted it). */
    struct ps5wl_venus_allocation gravity[4] = {{0}};
    assert(!ps5wl_venus_alloc(PS5WL_VENUS_GRANULE, PS5WL_VENUS_GRANULE,
                             &gravity[0]));
    for (unsigned i = 1; i < 4; ++i)
        assert(!ps5wl_venus_alloc(32 * MIB, PS5WL_VENUS_GRANULE, &gravity[i]));
    for (unsigned i = 0; i < 4; ++i) {
        assert(gravity[i].pool_handle == 0x89ab && gravity[i].address);
        ps5wl_venus_free(&gravity[i]);
    }
    struct ps5wl_venus_allocation blobs[2048] = {{0}};
    for (size_t i = 0; i < 2048; ++i) {
        assert(!ps5wl_venus_alloc(PS5WL_VENUS_GRANULE, PS5WL_VENUS_GRANULE,
                                 &blobs[i]));
        memset(blobs[i].address, (int)(i & 0xff), PS5WL_VENUS_GRANULE);
    }
    assert(!ps5wl_venus_capacity(&length, &free_bytes));
    assert(length == 512 * MIB &&
           free_bytes == length - 2048 * PS5WL_VENUS_GRANULE);
    for (size_t i = 0; i < 2048; i += 2) ps5wl_venus_free(&blobs[i]);
    for (size_t i = 0; i < 2048; i += 2)
        assert(!ps5wl_venus_alloc(PS5WL_VENUS_GRANULE, PS5WL_VENUS_GRANULE,
                                 &blobs[i]));
    for (size_t i = 0; i < 2048; ++i) ps5wl_venus_free(&blobs[i]);
    assert(!ps5wl_venus_capacity(&length, &free_bytes) && length == free_bytes);
    /* Superposition's failing 180 KiB private HOST3D blob needs two
     * distinct pool ranges: 16 KiB-aligned guest bytes and a private shadow.
     * 1024 live + 2048 create/unref cycles exercise fragmentation and reuse
     * without faulting in the 384 MiB reserved VA on this host. */
    const size_t guest_bytes = 184320;
    const size_t guest_span = (guest_bytes + PS5WL_VENUS_GRANULE - 1) &
                              ~(size_t)(PS5WL_VENUS_GRANULE - 1);
    const size_t physical_span = (guest_span + guest_bytes + PS5WL_VENUS_GRANULE - 1) &
                                  ~(size_t)(PS5WL_VENUS_GRANULE - 1);
    struct ps5wl_venus_allocation scene[1024] = {{0}};
    for (size_t i = 0; i < 1024; ++i) {
        assert(!ps5wl_venus_alloc(guest_span + guest_bytes, PS5WL_VENUS_GRANULE,
                                 &scene[i]));
        assert(scene[i].span == physical_span);
        *(volatile unsigned char *)scene[i].address = (unsigned char)i;
        *(volatile unsigned char *)((char *)scene[i].address + guest_span) = (unsigned char)i;
    }
    assert(!ps5wl_venus_capacity(&length, &free_bytes));
    assert(free_bytes == length - 1024 * physical_span);
    for (size_t i = 0; i < 2048; ++i) {
        const size_t index = i % 1024;
        ps5wl_venus_free(&scene[index]);
        assert(!ps5wl_venus_alloc(guest_span + guest_bytes, PS5WL_VENUS_GRANULE,
                                 &scene[index]));
    }
    for (size_t i = 0; i < 1024; ++i) ps5wl_venus_free(&scene[i]);
    assert(!ps5wl_venus_capacity(&length, &free_bytes) && length == free_bytes);
    assert(!ps5wl_venus_unregister(0x89ab));
    assert(!ps5wl_venus_release(true));
    puts("ps5 Venus direct pool fake SDK: PASS");
    return 0;
}
