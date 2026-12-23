/* SPDX-License-Identifier: MIT */
/*
 * ps5_balloon_policy.h - gpud's half of the guest balloon (docs/PS5_GPU_BALLOON.md): what size the balloon should be.
 *
 * Two threads own two jobs (user ruling 2026-12-07).  This policy, in gpud's thread, sets the balloon's target; the core's balloon worker LOWERS it under guest
 * distress and clamps every request (cap, the pages on loan), and this policy reads what the core did and backs off.
 *
 * The target is what is needed and no more: the pages on loan, the bytes buffer allocations are waiting for right now (ps5wl_radv_balloon_waiting_bytes: each
 * waiter counted once, gone when it is served or gives up) and a small standing reserve for the driver's own small buffers.  It used to be the pages on loan
 * plus twice the last refused request, held for a minute, re-added on top of the loans once the request was served: a 625 MiB buffer drove the balloon to
 * 2.1 GiB with 1.4 GiB of it idle while the guest swapped.
 *
 * Giving back: a target above the need that the guest has not inflated to yet is lowered at once (nothing waits for it).  Pages the guest holds beyond the need
 * go back after they have been surplus for PS5_BALLOON_RETURN_MS, as much as stayed surplus for the whole of that time (what a load freed, not the noise of
 * small allocations).
 *
 * Pure functions of their inputs, so the host test runs every transition.
 */
#ifndef PS5_BALLOON_POLICY_H
#define PS5_BALLOON_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#define PS5_BALLOON_MIB UINT64_C(1048576)
#define PS5_BALLOON_PAGE_BYTES UINT64_C(4096)

/* Held and not lent (user ruling: "1GB balloon reserve is kind of nuts, it should be 64MB"). */
#define PS5_BALLOON_RESERVE_BYTES   (64 * PS5_BALLOON_MIB)
/* Partly inflated groups are unusable: ask for a sixteenth more than the reserve. */
#define PS5_BALLOON_DUST_NUM 17u
#define PS5_BALLOON_DUST_DEN 16u
#define PS5_BALLOON_RETURN_MS      5000u    /* pages surplus for this long go back to the guest */
#define PS5_BALLOON_CLAMP_RETRY_MS 10000u   /* the core refused a raise (guest in distress, or the cap): ask again after this */

struct ps5_balloon_policy_in {
    uint64_t now_ms;
    uint64_t lent_bytes;            /* groups on loan to buffers right now (ps5wl_radv_balloon_lent_bytes), read BEFORE waiting_bytes */
    uint64_t waiting_bytes;         /* what the allocations waiting on the balloon still need (ps5wl_radv_balloon_waiting_bytes) */
    uint64_t demand_bytes;          /* demand recorded since the last step: something could not be served at once */
    uint64_t target_pages;          /* the core's QUERY: current target and what the guest holds, in 4 KiB pages */
    uint64_t actual_pages;
};

struct ps5_balloon_policy {
    uint64_t surplus_since_ms;      /* 0 = the guest holds nothing beyond the need */
    uint64_t surplus_pages;         /* the least surplus seen since then */
    uint64_t retry_ms;              /* no raise before this time */
    uint64_t asked_pages;           /* what the last TARGET asked for */
    bool raise_pending;             /* the last TARGET was a raise whose outcome the next tick reads */
    unsigned clamp_streak;          /* consecutive raises the core clamped: the retry window doubles, up to 8x */
};

/* The balloon size that covers `lent_bytes` on loan, `waiting_bytes` wanted and the standing reserve, in 4 KiB pages. */
static inline uint64_t
ps5_balloon_policy_pages(uint64_t lent_bytes, uint64_t waiting_bytes)
{
    const uint64_t held = (PS5_BALLOON_RESERVE_BYTES * PS5_BALLOON_DUST_NUM + PS5_BALLOON_DUST_DEN - 1) / PS5_BALLOON_DUST_DEN;
    return (lent_bytes + waiting_bytes + held + PS5_BALLOON_PAGE_BYTES - 1) / PS5_BALLOON_PAGE_BYTES;
}

/* One policy tick.  Returns true when the balloon's target should be set to *want_pages. */
static inline bool
ps5_balloon_policy_step(struct ps5_balloon_policy *p, const struct ps5_balloon_policy_in *in, uint64_t *want_pages)
{
    const uint64_t need = ps5_balloon_policy_pages(in->lent_bytes, in->waiting_bytes);

    /* The core clamped the last request (cap, guest in distress): the target it keeps is below what was asked. */
    if (p->raise_pending && in->target_pages < p->asked_pages) {
        const unsigned shift = p->clamp_streak < 3 ? p->clamp_streak : 3;

        p->retry_ms = in->now_ms + ((uint64_t)PS5_BALLOON_CLAMP_RETRY_MS << shift);
        p->clamp_streak++;
        p->asked_pages = in->target_pages;
    } else if (p->raise_pending) {
        p->clamp_streak = 0;
    }
    p->raise_pending = false;
    /* A buffer is waiting NOW: the backoff after earlier clamps does not apply.  Without this a streak of clamps made the raise wait up to 80 s. */
    if (in->demand_bytes != 0 || in->waiting_bytes != 0) {
        p->retry_ms = 0;
        p->clamp_streak = 0;
    }

    if (need >= in->target_pages) {
        p->surplus_since_ms = 0;
        if (need == in->target_pages || in->now_ms < p->retry_ms)
            return false;
        p->asked_pages = *want_pages = need;
        p->raise_pending = true;
        return true;
    }
    /* The guest is still inflating toward more than anything needs (a waiter was served from elsewhere or gave up): stop it where it is, or at the need. */
    if (in->actual_pages < in->target_pages) {
        p->asked_pages = *want_pages = in->actual_pages > need ? in->actual_pages : need;
        return true;
    }
    /* Held and not needed. */
    {
        const uint64_t surplus = in->target_pages - need;

        if (p->surplus_since_ms == 0) {
            p->surplus_since_ms = in->now_ms ? in->now_ms : 1;
            p->surplus_pages = surplus;
        } else if (surplus < p->surplus_pages) {
            p->surplus_pages = surplus;
        }
        if (in->now_ms - p->surplus_since_ms < PS5_BALLOON_RETURN_MS)
            return false;
        p->surplus_since_ms = 0;
        p->asked_pages = *want_pages = in->target_pages - p->surplus_pages;
        return true;
    }
}

/* One poll of the policy thread, over the things it reads and sets, so the retry behaviour is host-tested: the core's QUERY fails until the guest has booted (no
 * balloon device yet, or no BIND yet) and the poll just returns; it never gives up, the next tick asks again.  `*last_rc` is the last QUERY result the caller
 * reported; `note` is called with the QUERY result when it changes and with each TARGET it sets. */
struct ps5_balloon_io {
    void *ctx;
    int (*query)(void *ctx, uint64_t *target_pages, uint64_t *actual_pages);               /* the core's QUERY: 0 or an error */
    int (*set_target)(void *ctx, uint64_t want_pages, uint64_t *kept_pages);               /* the core's TARGET */
    uint64_t (*lent_bytes)(void *ctx);
    uint64_t (*waiting_bytes)(void *ctx);                                                  /* what waiting allocations still need */
    uint64_t (*demand_bytes)(void *ctx);                                                   /* read and cleared */
    uint64_t (*now_ms)(void *ctx);
    void (*note)(void *ctx, const char *what, int rc, uint64_t a, uint64_t b, const struct ps5_balloon_policy_in *in);
};

static inline void
ps5_balloon_policy_poll(struct ps5_balloon_policy *p, const struct ps5_balloon_io *io, int *last_rc)
{
    struct ps5_balloon_policy_in in = {0};
    const int qrc = io->query(io->ctx, &in.target_pages, &in.actual_pages);
    if (qrc != *last_rc) {
        io->note(io->ctx, "query", qrc, in.target_pages, in.actual_pages, &in);
        *last_rc = qrc;
    }
    if (qrc != 0)
        return;                          /* no balloon yet: ask again next tick */
    in.now_ms = io->now_ms(io->ctx);
    /* Lent first: a waiter leaves waiting_bytes before its groups are counted as lent, so this order can only under-read the need for one tick. */
    in.lent_bytes = io->lent_bytes(io->ctx);
    in.demand_bytes = io->demand_bytes(io->ctx);
    in.waiting_bytes = io->waiting_bytes(io->ctx);
    uint64_t want = 0, kept = 0;
    if (ps5_balloon_policy_step(p, &in, &want)) {
        const int rc = io->set_target(io->ctx, want, &kept);
        io->note(io->ctx, "target", rc, want, kept, &in);
    }
}

#endif
