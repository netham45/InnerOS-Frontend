#include "gpud_direct.h"
#include "virglrenderer.h"

#include <assert.h>
#include <stdio.h>

int main(void)
{
    const uint32_t mappable = VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE;
    const uint32_t shareable = VIRGL_RENDERER_BLOB_FLAG_USE_SHAREABLE;
    const uint32_t cross = VIRGL_RENDERER_BLOB_FLAG_USE_CROSS_DEVICE;
    const uint64_t size = 32u << 20;

    const uint64_t small = 4u << 10, uneven = 20u << 10;
    assert(!gpud_direct_route(true, true, false, false, false, small));
    assert(!gpud_direct_route(true, true, false, false, false, uneven));
    assert(gpud_direct_route(true, true, false, false, false, size));
    assert(!gpud_direct_route(true, true, false, false, false, 0));
    assert(!gpud_direct_route(false, true, false, false, false, size));
    assert(!gpud_direct_route(true, false, false, false, false, size));
    assert(!gpud_direct_route(true, true, true, false, false, size));
    assert(!gpud_direct_route(true, true, false, true, false, size));
    assert(!gpud_direct_route(true, true, false, false, true, size));

    /* Cached and non-cached coherent types are each independently eligible;
     * only repeats of the same type on the same heap are address32 aliases. */
    assert(gpud_direct_any_duplicate(6, 0, 6, 0));
    assert(gpud_direct_any_duplicate(14, 0, 14, 0));
    assert(!gpud_direct_any_duplicate(6, 0, 14, 0));
    assert(!gpud_direct_any_duplicate(14, 0, 6, 0));
    assert(!gpud_direct_any_duplicate(6, 0, 6, 1));

    assert(gpud_blob_fd_span(small) == 16u << 10);
    assert(gpud_blob_fd_span(uneven) == 32u << 10);
    assert(gpud_blob_fd_span(size) == size);
    assert(!gpud_direct_blob_matches(small, gpud_blob_fd_span(small), mappable));
    assert(!gpud_direct_blob_matches(uneven, gpud_blob_fd_span(uneven), mappable));
    assert(gpud_direct_blob_matches(size, size, mappable));
    assert(!gpud_direct_blob_matches(size, size, mappable | shareable));
    assert(!gpud_direct_blob_matches(size, size, mappable | cross));
    assert(!gpud_direct_blob_matches(size, size, 0));
    assert(!gpud_direct_blob_matches(0, 0, mappable));
    assert(!gpud_direct_blob_matches(size - 1, size - 1, mappable));
    assert(!gpud_direct_blob_matches(size, size + GPUD_DIRECT_PAGE, mappable));
    assert(!gpud_direct_blob_matches(size + GPUD_DIRECT_PAGE, size, mappable));
    puts("venus-direct-policy: 27 checks passed");
    return 0;
}
