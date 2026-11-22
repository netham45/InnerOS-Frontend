/* Focused host fixture for PS5 staging and full-pool readback scratch:
 * cc -std=gnu11 -Wall -Wextra -Werror -pthread \
 *    gpu-server/tests/ps5-staging-pool.c -o ~/lkl-kernel/build/winevenus-ps5-staging-pool-test &&
 * ~/lkl-kernel/build/winevenus-ps5-staging-pool-test
 */
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <sys/mman.h>
static int fail_anonymous, map_calls;
static void *staging_mmap(void *address, size_t length, int prot, int flags,
                          int fd, off_t offset)
{
    map_calls++;
    if (fail_anonymous) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    return mmap(address, length, prot, flags, fd, offset);
}
#define PS5WL_STAGING_MMAP staging_mmap
#include "../vtest/ps5_staging_pool.h"
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pthread_t sdk_thread;
static int queries, allocations, maps, unmaps, releases, fail_unmap;
static int64_t physical;
static size_t physical_size, low_available = 992u * 1024u * 1024u;
static void *mapping;
static void fake_log(const char *format, ...)
{
    (void)format;
}
int32_t sceKernelAvailableDirectMemorySize(int64_t start, int64_t end, size_t align,
                                            int64_t *out_start, size_t *available)
{
    assert(pthread_equal(pthread_self(), sdk_thread));
    assert(start == 0 && end == PS5WL_STAGING_LOW_END && align == PS5WL_STAGING_LEAF);
    queries++;
    *out_start = 0;
    *available = physical_size ? (size_t)physical : low_available;
    return 0;
}
int32_t sceKernelAllocateDirectMemory(int64_t start, int64_t end, size_t bytes,
                                       size_t align, int type, int64_t *out)
{
    assert(pthread_equal(pthread_self(), sdk_thread));
    assert(!physical_size && type == 12 && align == PS5WL_STAGING_LEAF);
    assert(bytes >= PS5WL_STAGING_MIN && bytes <= PS5WL_STAGING_BYTES);
    assert(start == (int64_t)(low_available - bytes) && end == (int64_t)low_available);
    allocations++;
    physical = start;
    physical_size = bytes;
    *out = physical;
    return 0;
}
int32_t sceKernelMapDirectMemory(void **out, size_t bytes, int protection,
                                 int flags, int64_t start, size_t align)
{
    assert(pthread_equal(pthread_self(), sdk_thread));
    assert(physical_size == bytes && physical == start);
    assert(protection == 0x03 && flags == 0 && align == PS5WL_STAGING_LEAF);
    assert(!mapping && !posix_memalign(&mapping, align, bytes));
    maps++;
    *out = mapping;
    return 0;
}
int32_t sceKernelMunmap(void *address, size_t bytes)
{
    assert(pthread_equal(pthread_self(), sdk_thread));
    assert(address == mapping && bytes == physical_size);
    unmaps++;
    if (fail_unmap) return -5;
    free(mapping);
    mapping = NULL;
    return 0;
}
int32_t sceKernelReleaseDirectMemory(int64_t start, size_t bytes)
{
    assert(pthread_equal(pthread_self(), sdk_thread));
    assert(!mapping && start == physical && bytes == physical_size);
    releases++;
    physical = 0;
    physical_size = 0;
    return 0;
}
static struct ps5wl_staging_pool pool = {
    .mutex = PTHREAD_MUTEX_INITIALIZER, .log = fake_log,
};
static void *worker(void *opaque)
{
    uintptr_t worker_id = (uintptr_t)opaque;
    for (unsigned i = 0; i < 600; i++) {
        struct ps5wl_staging_allocation a = {0}, b = {0};
        size_t first = (i % 31 + 1) * 16384u;
        assert(!ps5wl_staging_alloc(&pool, (uint32_t)worker_id, first, &a));
        memset(a.address, (int)(worker_id + 1), first);
        assert(!ps5wl_staging_alloc(&pool, (uint32_t)worker_id, 16384, &b));
        assert((char *)a.address + a.span <= (char *)b.address ||
               (char *)b.address + b.span <= (char *)a.address);
        assert(((unsigned char *)a.address)[first - 1] == worker_id + 1);
        ps5wl_staging_free(&pool, (uint32_t)worker_id, &b);
        ps5wl_staging_free(&pool, (uint32_t)worker_id, &a);
    }
    return NULL;
}
int main(void)
{
    sdk_thread = pthread_self();
    low_available = PS5WL_STAGING_MIN + PS5WL_STAGING_LOW_RESERVE +
                    PS5WL_STAGING_VIDEO_MARGIN - PS5WL_STAGING_LEAF;
    assert(ps5wl_staging_prepare(&pool) == -ENOMEM);
    assert(queries == 1 && allocations == 0 && maps == 0);
    low_available = 992u * 1024u * 1024u;
    assert(!ps5wl_staging_prepare(&pool));
    assert(pool.length == PS5WL_STAGING_BYTES);
    assert(queries == 3 && allocations == 1 && maps == 1);
    assert(!ps5wl_staging_prepare(&pool) && queries == 3);
    const int stable_queries = queries, stable_allocations = allocations, stable_maps = maps;

    struct ps5wl_staging_allocation large = {0}, scratch = {0}, other = {0};
    assert(!ps5wl_staging_alloc(&pool, 7, 66355200u, &large));
    assert(large.span == ((66355200u + PS5WL_STAGING_GRANULE - 1) &
                          ~(PS5WL_STAGING_GRANULE - 1)));
    size_t small_live = 0;
    bool anonymous = false;
    assert(!ps5wl_staging_snapshot_take(&pool, 7, PS5WL_STAGING_LEAF,
                                        &small_live, 160u * 1024u * 1024u,
                                        &scratch, &anonymous));
    assert(!anonymous && !small_live && scratch.address != large.address);
    ps5wl_staging_free(&pool, 7, &scratch);
    assert(!ps5wl_staging_alloc(&pool, 8, 32u * 1024u * 1024u, &other));
    assert(ps5wl_staging_alloc(&pool, 9, pool.length, &scratch) == ENOMEM);
    assert(!scratch.address && pool.free_bytes < pool.length);
    ps5wl_staging_free(&pool, 8, &other);
    ps5wl_staging_free(&pool, 7, &large);
    assert(pool.free_bytes == pool.length && ps5wl_staging_largest_locked(&pool) == pool.length);
    /* An anonymous ENOMEM, including the small quota, must use an available
     * direct span. The alternate route is not charged to small_live. */
    struct ps5wl_staging_backing_result result;
    struct ps5wl_staging_allocation backing = {0};
    const size_t failed_small = 831488;
    fail_anonymous = 1;
    int before_maps = map_calls;
    assert(!ps5wl_staging_backing_take(&pool, 10, failed_small, false,
                                      small_live, 160u << 20, &backing, &result));
    assert(map_calls == before_maps + 1 && result.anonymous_status == ENOMEM &&
           result.direct_status == 0 && !result.anonymous &&
           result.address == backing.address && backing.span >= failed_small);
    ps5wl_staging_free(&pool, 10, &backing);
    fail_anonymous = 0;
    before_maps = map_calls;
    assert(!ps5wl_staging_backing_take(&pool, 11, failed_small, false,
                                      160u << 20, 160u << 20, &backing, &result));
    assert(map_calls == before_maps && result.anonymous_status == ENOMEM &&
           result.direct_status == 0 && !result.anonymous);
    ps5wl_staging_free(&pool, 11, &backing);
    assert(pool.free_bytes == pool.length && !small_live);
    /* The core allows 256 MiB live backing; PULL must still have scratch
     * without asking another PS5 worker to allocate or map direct memory. */
    assert(!ps5wl_staging_alloc(&pool, 7, pool.length, &large));
    assert(!ps5wl_staging_snapshot_take(&pool, 7, PS5WL_STAGING_LEAF,
                                        &small_live, 160u * 1024u * 1024u,
                                        &scratch, &anonymous));
    assert(anonymous && scratch.address && !scratch.block);
    assert(small_live == PS5WL_STAGING_LEAF && !pool.free_bytes);
    ((char *)scratch.address)[PS5WL_STAGING_LEAF - 1] = 0x5a;
    assert(((char *)scratch.address)[PS5WL_STAGING_LEAF - 1] == 0x5a);
    free(scratch.address);
    small_live -= scratch.span;
    scratch = (struct ps5wl_staging_allocation){0};
    assert(!small_live && !pool.free_bytes);
    assert(ps5wl_staging_snapshot_take(&pool, 7, PS5WL_STAGING_LEAF,
                                       &small_live, 0, &scratch, &anonymous) == ENOMEM);
    assert(!scratch.address && !small_live);
    ps5wl_staging_free(&pool, 7, &large);
    assert(pool.free_bytes == pool.length);
    /* Full direct-pool exhaustion falls back to anonymous only if that quota
     * and mmap both permit it. Failed routes leave the pool unchanged. */
    assert(!ps5wl_staging_alloc(&pool, 12, pool.length, &large));
    before_maps = map_calls;
    assert(!ps5wl_staging_backing_take(&pool, 13, 8u << 20, true,
                                      small_live, 160u << 20, &backing, &result));
    assert(map_calls == before_maps + 1 && result.direct_status == ENOMEM &&
           result.anonymous_status == 0 && result.anonymous && result.address);
    assert(!backing.address && !pool.free_bytes && !small_live);
    assert(!munmap(result.address, 8u << 20));
    assert(ps5wl_staging_backing_take(&pool, 14, 8u << 20, true,
                                     160u << 20, 160u << 20, &backing, &result) == ENOMEM);
    assert(result.direct_status == ENOMEM && result.anonymous_status == ENOMEM &&
           !result.address && !backing.address && !pool.free_bytes);
    fail_anonymous = 1;
    assert(ps5wl_staging_backing_take(&pool, 15, failed_small, false,
                                     small_live, 160u << 20, &backing, &result) == ENOMEM);
    assert(result.anonymous_status == ENOMEM && result.direct_status == ENOMEM &&
           !result.address && !backing.address && !pool.free_bytes);
    fail_anonymous = 0;
    ps5wl_staging_free(&pool, 12, &large);
    assert(pool.free_bytes == pool.length);

    struct ps5wl_staging_allocation many[128] = {{0}};
    for (unsigned i = 0; i < 128; i++)
        assert(!ps5wl_staging_alloc(&pool, i + 100, 16384, &many[i]));
    for (unsigned i = 1; i < 128; i += 2)
        ps5wl_staging_free(&pool, i + 100, &many[i]);
    for (unsigned i = 1; i < 128; i += 2)
        assert(!ps5wl_staging_alloc(&pool, i + 100, 16384, &many[i]));
    for (unsigned i = 0; i < 128; i++)
        ps5wl_staging_free(&pool, i + 100, &many[i]);
    assert(ps5wl_staging_largest_locked(&pool) == pool.length);

    pthread_t threads[8];
    for (uintptr_t i = 0; i < 8; i++)
        assert(!pthread_create(&threads[i], NULL, worker, (void *)i));
    for (unsigned i = 0; i < 8; i++) assert(!pthread_join(threads[i], NULL));
    assert(pool.free_bytes == pool.length && ps5wl_staging_largest_locked(&pool) == pool.length);
    assert(queries == stable_queries && allocations == stable_allocations && maps == stable_maps);
    fail_unmap = 1;
    assert(ps5wl_staging_release(&pool) == -EBUSY && mapping && releases == 0);
    fail_unmap = 0;
    assert(!ps5wl_staging_release(&pool));
    assert(!mapping && unmaps == 2 && releases == 1);
    low_available = 704u * 1024u * 1024u;
    assert(!ps5wl_staging_prepare(&pool));
    assert(pool.length == 128u * 1024u * 1024u);
    assert(queries == stable_queries + 2 && allocations == stable_allocations + 1 &&
           maps == stable_maps + 1);
    assert(!ps5wl_staging_release(&pool) && releases == 2);
    puts("PS5 staging pool fake-SDK fixture passed");
    return 0;
}
