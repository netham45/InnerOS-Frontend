#define _POSIX_C_SOURCE 200809L
#include "gpud_direct.h"
#include "virglrenderer.h"

#include <assert.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

static void test_small_host_visible_map(bool enabled)
{
    /* A 4 KiB uniform buffer must remain FD-backed even when Direct is on.
     * Its backing object covers a full host page, but its Vulkan size does not. */
    const uint64_t size = 4096;
    assert(!gpud_direct_route(enabled, true, false, false, false, size));
    const uint64_t span = gpud_blob_fd_span(size);
    assert(span == GPUD_DIRECT_PAGE);
    FILE *file = tmpfile();
    assert(file);
    const int sized = ftruncate(fileno(file), (off_t)span);
    assert(!sized);
    uint8_t *mapped = mmap(NULL, span, PROT_READ | PROT_WRITE, MAP_SHARED, fileno(file), 0);
    assert(mapped != MAP_FAILED);
    uint8_t *again = mmap(NULL, span, PROT_READ | PROT_WRITE, MAP_SHARED, fileno(file), 0);
    assert(again != MAP_FAILED);
    mapped[size - 1] = enabled ? 0x5a : 0xa5;
    assert(again[size - 1] == (enabled ? 0x5a : 0xa5));
    const int unmapped = munmap(again, span) | munmap(mapped, span);
    assert(!unmapped);
    const int closed = fclose(file);
    assert(!closed);
}

int main(void)
{
    const uint32_t mappable = VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE;
    const uint32_t shareable = VIRGL_RENDERER_BLOB_FLAG_USE_SHAREABLE;
    const uint32_t cross = VIRGL_RENDERER_BLOB_FLAG_USE_CROSS_DEVICE;
    const uint64_t size = 32u << 20;

    assert(gpud_direct_route(true, true, false, false, false, size));
    assert(!gpud_direct_route(false, true, false, false, false, size));
    assert(!gpud_direct_route(true, false, false, false, false, size));
    assert(!gpud_direct_route(true, true, true, false, false, size));
    assert(!gpud_direct_route(true, true, false, true, false, size));
    assert(!gpud_direct_route(true, true, false, false, true, size));
    assert(!gpud_direct_route(true, true, false, false, false, 0));
    assert(!gpud_direct_route(true, true, false, false, false, 4096));
    /* Path of Exile 2's 82743296-byte upload heap (4 KiB-aligned only) routes direct, rounded up. */
    assert(gpud_direct_route(true, true, false, false, false, 82743296));
    assert(gpud_direct_route(true, true, false, false, false, GPUD_DIRECT_ROUND_MIN));
    assert(!gpud_direct_route(true, true, false, false, false, GPUD_DIRECT_ROUND_MIN - 4096));
    assert(!gpud_direct_route(true, true, true, false, false, 82743296));
    assert(gpud_direct_aligned_size(size));
    assert(!gpud_direct_aligned_size(4096));
    assert(gpud_blob_fd_span(4096) == GPUD_DIRECT_PAGE);
    assert(gpud_blob_fd_span(GPUD_DIRECT_PAGE + 1) == 2 * GPUD_DIRECT_PAGE);
    test_small_host_visible_map(false);
    test_small_host_visible_map(true);

    /* Cached and non-cached coherent types are each independently eligible;
     * only repeats of the same type on the same heap are address32 aliases. */
    assert(gpud_direct_any_duplicate(6, 0, 6, 0));
    assert(gpud_direct_any_duplicate(14, 0, 14, 0));
    assert(!gpud_direct_any_duplicate(6, 0, 14, 0));
    assert(!gpud_direct_any_duplicate(14, 0, 6, 0));
    assert(!gpud_direct_any_duplicate(6, 0, 6, 1));

    assert(gpud_direct_blob_matches(size, size, mappable));
    assert(!gpud_direct_blob_matches(size, size, mappable | shareable));
    assert(!gpud_direct_blob_matches(size, size, mappable | cross));
    assert(!gpud_direct_blob_matches(size, size, 0));
    assert(!gpud_direct_blob_matches(0, 0, mappable));
    assert(!gpud_direct_blob_matches(size - 1, size - 1, mappable));
    assert(gpud_direct_blob_matches(size - 1, size, mappable));           /* rounded allocation */
    assert(gpud_direct_blob_matches(82743296, 82755584, mappable));
    assert(!gpud_direct_blob_matches(82743296, 82743296, mappable));
    assert(!gpud_direct_blob_matches(size, size + GPUD_DIRECT_PAGE, mappable));
    assert(!gpud_direct_blob_matches(size + GPUD_DIRECT_PAGE, size, mappable));
    puts("venus-direct-policy: 4 KiB FD-backed map with Direct off/on passed");
    return 0;
}
