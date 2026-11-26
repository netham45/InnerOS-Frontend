/* Unit test of vtest/gpud_worker_watch.h.
 * cc -std=gnu11 -Wall -Wextra -Werror -Igpu-server/vtest -o build/gpud/gpud-worker-watch gpu-server/tests/gpud-worker-watch.c && build/gpud/gpud-worker-watch */
#include "gpud_worker_watch.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    struct gpud_pending_watch w = {0};
    /* idle worker, empty socket: never reported, however long */
    for (uint64_t t = 1000; t < 100000; t += 1000) assert(!gpud_pending_tick(&w, t, 500, 0));
    /* bytes appear and are consumed within the stall window (worker re-enters POLL): no report */
    assert(!gpud_pending_tick(&w, 100000, 500, 64));
    assert(!gpud_pending_tick(&w, 101000, 500, 64));
    assert(!gpud_pending_tick(&w, 101500, 101400, 0));              /* consumed, new POLL phase */
    assert(!gpud_pending_tick(&w, 103000, 101400, 0));
    /* the same bytes sit unread for 2 s: reported once, then every 5 s */
    struct gpud_pending_watch s = {0};
    assert(!gpud_pending_tick(&s, 200000, 150000, 100));            /* first sighting */
    assert(!gpud_pending_tick(&s, 201000, 150000, 100));
    assert(!gpud_pending_tick(&s, 201999, 150000, 100));
    assert(gpud_pending_tick(&s, 202000, 150000, 100));             /* 2 s pending */
    assert(!gpud_pending_tick(&s, 203000, 150000, 100));
    assert(!gpud_pending_tick(&s, 206999, 150000, 100));
    assert(gpud_pending_tick(&s, 207000, 150000, 100));             /* next report 5 s later */
    /* a new request landing after an idle stretch is a new sighting, not an old stall */
    struct gpud_pending_watch n = {0};
    assert(!gpud_pending_tick(&n, 300000, 1000, 0));
    assert(!gpud_pending_tick(&n, 330000, 1000, 8));
    assert(!gpud_pending_tick(&n, 331000, 1000, 8));
    assert(gpud_pending_tick(&n, 332000, 1000, 8));
    /* clock going backwards never reports */
    struct gpud_pending_watch b = {0};
    assert(!gpud_pending_tick(&b, 50000, 1, 8));
    assert(!gpud_pending_tick(&b, 40000, 1, 8));
    puts("GPUD_WORKER_WATCH PASS");
    return 0;
}
