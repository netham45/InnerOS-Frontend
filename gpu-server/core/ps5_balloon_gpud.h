/* SPDX-License-Identifier: MIT */
/*
 * ps5_balloon_gpud.h - the glue between gpud's policy thread and the core's balloon ctl, as a header so the end-to-end test (lkl-freebsd scripts/core-balloon.py, `lklctl balloon gpu-e2e`) runs
 * the same code gpud does: how a TARGET goes out and how the policy thread waits between polls.
 */
#ifndef PS5_BALLOON_GPUD_H
#define PS5_BALLOON_GPUD_H

#include <stdbool.h>
#include <stdint.h>

#include "ps5_balloon_heap.h"
#include "ps5_balloon_policy.h"

struct ps5_balloon_gpud {
    int (*ctl)(unsigned op, void *args);    /* the compositor's bound core ctl channel (0 or an errno; -errno from some bindings) */
};

static inline int
ps5_balloon_gpud_set_target(struct ps5_balloon_gpud *g, uint64_t want, uint64_t *kept)
{
    struct ps5_balloon_ctl target = {.size = sizeof(target), .cmd = PS5_BALLOON_TARGET, .target_pages = want};
    const int rc = g->ctl(PS5_BALLOON_CTL_OP, &target);
    *kept = target.target_pages;
    return rc;
}

/* How the policy thread waits between polls: 10 ms slices up to 250 ms, and after 50 ms it polls at once when a buffer has recorded a demand it could not serve (Mesa 0137's counter; NULL for a libvulkan
 * without it) and the core answers (a failing QUERY clears nothing, so the counter would spin the poll).  At most 20 polls a second from the demand path. */
struct ps5_balloon_nap {
    void *ctx;
    bool (*stopped)(void *ctx);
    uint64_t (*pending)(void *ctx);     /* optional */
    void (*sleep_ms)(void *ctx, unsigned ms);
};

static inline void
ps5_balloon_gpud_nap(const struct ps5_balloon_nap *nap, int last_query_rc)
{
    for (int slice = 0; slice < 25 && !nap->stopped(nap->ctx); slice++) {
        nap->sleep_ms(nap->ctx, 10);
        if (slice >= 4 && last_query_rc == 0 && nap->pending && nap->pending(nap->ctx) != 0)
            break;
    }
}

#endif
