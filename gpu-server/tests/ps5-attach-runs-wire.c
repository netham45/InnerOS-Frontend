/* ATTACH_RUNS request decoding against the exact words the core sends.
 * cc -std=c11 -Wall -Wextra -Werror -Igpu-server/vtest -o build/gpud/ps5-attach-runs-wire \
 *    gpu-server/tests/ps5-attach-runs-wire.c && build/gpud/ps5-attach-runs-wire */
#include "ps5_attach_runs_wire.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    enum { max_runs = (1u << 30) / 4096u };
    struct ps5wl_attach_runs_req q;
    /* g37 first resource: one 4096 B run, core words [id, total=1, start=0, n=1] + run */
    const uint32_t one[] = {9, 1, 0, 1, 0x1000, 0, 4096};
    assert(ps5wl_attach_runs_decode(one, 7, max_runs, &q));
    assert(q.id == 9 && q.total == 1 && q.start == 0 && q.count == 1 && q.runs == one + 4);
    /* g37 id=4: 86 runs in one request */
    uint32_t big[4 + 86 * 3] = {4, 86, 0, 86};
    assert(ps5wl_attach_runs_decode(big, 4 + 86 * 3, max_runs, &q));
    assert(q.total == 86 && q.start == 0 && q.count == 86);
    /* chunked: 300 runs = 128 + 128 + 44; each chunk's start advances */
    uint32_t chunk[4 + 128 * 3] = {5, 300, 128, 128};
    assert(ps5wl_attach_runs_decode(chunk, 4 + 128 * 3, max_runs, &q) && q.start == 128);
    chunk[2] = 256; chunk[3] = 44;
    assert(ps5wl_attach_runs_decode(chunk, 4 + 44 * 3, max_runs, &q) && q.start + q.count == q.total);
    /* refusals */
    chunk[2] = 257;
    assert(!ps5wl_attach_runs_decode(chunk, 4 + 44 * 3, max_runs, &q));      /* overruns total */
    const uint32_t swapped[] = {9, 0, 1, 1, 0, 0, 4096};                    /* start/total swapped */
    assert(!ps5wl_attach_runs_decode(swapped, 7, max_runs, &q));
    const uint32_t zero[] = {9, 1, 0, 0};
    assert(!ps5wl_attach_runs_decode(zero, 4, max_runs, &q));
    assert(!ps5wl_attach_runs_decode(one, 7, 0, &q));                       /* over max total */
    assert(!ps5wl_attach_runs_decode(one, 8, max_runs, &q));                 /* length mismatch */
    uint32_t over[4 + 129 * 3] = {1, 500, 0, 129};
    assert(!ps5wl_attach_runs_decode(over, 4 + 129 * 3, max_runs, &q));     /* > 128 per chunk */
    uint32_t fragmented[7] = {7, 16384, 0, 1, 0, 0, 4096};
    assert(ps5wl_attach_runs_decode(fragmented, 7, max_runs, &q));         /* 64 MiB, fully fragmented */
    fragmented[1] = max_runs + 1;
    assert(!ps5wl_attach_runs_decode(fragmented, 7, max_runs, &q));        /* impossible resource count */
    puts("ps5-attach-runs-wire PASS");
    return 0;
}
