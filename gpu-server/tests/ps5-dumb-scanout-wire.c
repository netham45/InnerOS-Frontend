/* Dumb-scanout request decoding against the words the core sends.
 * cc -std=c11 -Wall -Wextra -Werror -Igpu-server/vtest -o build/gpud/ps5-dumb-scanout-wire \
 *    gpu-server/tests/ps5-dumb-scanout-wire.c && build/gpud/ps5-dumb-scanout-wire */
#include "ps5_dumb_scanout_wire.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    struct ps5wl_dumb_begin b;
    const uint32_t begin[] = {1920, 1080, 7680, 2, 3};          /* a 1080p XRGB BO in 3 runs */
    assert(ps5wl_dumb_begin_decode(begin, 5, &b) && b.total == 3 && b.stride == 7680);
    const uint32_t shortstride[] = {1920, 1080, 7000, 2, 3};
    assert(!ps5wl_dumb_begin_decode(shortstride, 5, &b));
    const uint32_t badfmt[] = {1920, 1080, 7680, 99, 3};
    assert(!ps5wl_dumb_begin_decode(badfmt, 5, &b));
    assert(!ps5wl_dumb_begin_decode(begin, 4, &b));
    assert(ps5wl_dumb_begin_decode(begin, 5, &b));

    struct ps5wl_dumb_runs_req q;
    const uint32_t chunk[] = {1, 0, 0, 2, 0x100000, 0, 0x400000, 0x800000, 0, 0x200000};
    assert(ps5wl_dumb_runs_decode(chunk, 10, &q) && q.handle == 1 && q.start == 0 && q.count == 2 && q.runs == chunk + 4);
    const uint32_t nohandle[] = {0, 0, 0, 1, 0, 0, 0x4000};
    assert(!ps5wl_dumb_runs_decode(nohandle, 7, &q));
    assert(!ps5wl_dumb_runs_decode(chunk, 9, &q));

    /* 1080p BO = 8294400 B: runs 4 MiB + 4 MiB (last need not be a group multiple). */
    uint64_t off[] = {0x100000, 0x800000, 0x1000000};
    uint32_t len[] = {0x400000, 0x400000, 0x100000};
    uint64_t total = 0;
    assert(ps5wl_dumb_runs_check(&b, off, len, 3, 1ull << 30, &total) == 0 && total == 0x900000);
    len[1] = 0x300000; len[2] = 0x1000;     /* the last run may be short, but the BO must still fit */
    assert(ps5wl_dumb_runs_check(&b, off, len, 3, 1ull << 30, &total) != 0);
    len[1] = 0x400000; len[2] = 0x1000;
    assert(ps5wl_dumb_runs_check(&b, off, len, 3, 1ull << 30, &total) == 0);
    len[2] = 0x100000;
    off[1] = 0x800100;                                                      /* not 16 KiB aligned: scattered 4 KiB page */
    assert(ps5wl_dumb_runs_check(&b, off, len, 3, 1ull << 30, &total) != 0);
    off[1] = 0x800000; len[0] = 0x3ff000;                                   /* non-last run not a group multiple */
    assert(ps5wl_dumb_runs_check(&b, off, len, 3, 1ull << 30, &total) != 0);
    len[0] = 0x400000;
    assert(ps5wl_dumb_runs_check(&b, off, len, 3, 0x1000000, &total) != 0); /* beyond guest RAM */
    puts("ps5-dumb-scanout-wire PASS");
    return 0;
}
