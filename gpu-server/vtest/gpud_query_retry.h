/* When the owner of a VirGL context asks again for the query-gated fences its last poll could not retire (vtest.c, virgl_poll_client_queries).
 *
 * A guest fence whose stream held GL queries (KWin's render-time query on every composite, a game's occlusion queries) retires only on its
 * context's owner thread, which needs the renderer lock to read the query results.  The vrend sync thread wakes the owner once, when the GPU
 * is done; the owner's try-lock then fails whenever another connection is inside a submit (a game's SUBMIT_CMD2 holds the lock for 4-5 ms
 * of every frame) or anyone is queued for it.  The retry used to be 20 ms: KWin's composite had finished on the GPU after ~1 ms, its fence
 * retired 20 ms later, and every frame of a 60 Hz desktop with a game beside it took two vblanks or more.  (The Half-Life 2 session of
 * 2026-12-20, from its pf records: a wake-driven poll that retired nothing and, 20.1 ms later, the timer poll that retired the fence, in
 * 42 of 42 composites; 38 of those first polls lay inside another connection's submit.)
 *
 * Host test: tests/query-retry.c. */
#ifndef PS5WL_GPUD_QUERY_RETRY_H
#define PS5WL_GPUD_QUERY_RETRY_H

#include <stdbool.h>
#include <stdint.h>

#define GPUD_QUERY_RETRY_LOCK_MS 1u     /* the poll did not run: the renderer lock is held or queued for, or a peer's submit holds a resource this context shares; both end within a few ms */
#define GPUD_QUERY_RETRY_MAX_MS 20u     /* the longest wait between polls of a fence whose queries stay unavailable */

/* Milliseconds until the next poll.  failures counts the polls in a row (this one included, so at least 1) that did not retire the context's
 * fences.  lock_busy: the poll did not look at a query because the renderer lock was not free to it or another connection was inside a submit
 * on a resource this context shares: ask again in a millisecond, whatever the count (the holder lets go within one submit).  Otherwise vrend
 * ran the poll and found a query without a result: 1, 1, 2, 2, 4, 4, 8, 8, 16, 16 and then the longest wait, so a result that is slow to
 * appear costs a few polls and a stuck one a poll every 20 ms. */
static inline uint32_t gpud_query_retry_ms(unsigned failures, bool lock_busy)
{
    if (lock_busy)
        return GPUD_QUERY_RETRY_LOCK_MS;
    const unsigned step = failures ? (failures - 1u) / 2u : 0u;
    if (step >= 5u)
        return GPUD_QUERY_RETRY_MAX_MS;
    return 1u << step;
}

#endif
