/* Pending-bytes detector of the gpud worker watchdog (pure, host tested: tests/gpud-worker-watch.c).
 *
 * A worker idle in POLL with bytes already queued on its socket for seconds is a reader that does not read (gpud side);
 * a worker idle in POLL with an empty socket while the peer waits for a reply is a request that never arrived (peer or
 * transport side).  The R19 console run lost 34 s on a core CREATE_GLOBAL whose connection had no worker stall at all;
 * this tells the two cases apart.  The watchdog thread calls it once a second with FIONREAD of the worker's fd. */
#ifndef GPUD_WORKER_WATCH_H
#define GPUD_WORKER_WATCH_H
#include <stdbool.h>
#include <stdint.h>

#define GPUD_PENDING_STALL_MS 2000u
#define GPUD_PENDING_REPORT_MS 5000u

struct gpud_pending_watch {
    uint64_t poll_started_ms;   /* the POLL phase this state belongs to */
    uint64_t pending_since_ms;  /* first tick that saw bytes queued in that phase (0: none) */
    uint64_t reported_ms;
};

/* One watchdog tick for a worker in POLL.  Returns true when the stall is to be reported now. */
static inline bool gpud_pending_tick(struct gpud_pending_watch *w, uint64_t now_ms, uint64_t poll_started_ms,
                                     int queued_bytes)
{
    if (w->poll_started_ms != poll_started_ms) {   /* the worker left POLL and came back: a new idle period */
        w->poll_started_ms = poll_started_ms;
        w->pending_since_ms = 0;
    }
    if (queued_bytes <= 0) {
        w->pending_since_ms = 0;
        return false;
    }
    if (!w->pending_since_ms) {
        w->pending_since_ms = now_ms;
        return false;
    }
    if (now_ms < w->pending_since_ms || now_ms - w->pending_since_ms < GPUD_PENDING_STALL_MS)
        return false;
    if (w->reported_ms && now_ms - w->reported_ms < GPUD_PENDING_REPORT_MS)
        return false;
    w->reported_ms = now_ms;
    return true;
}
#endif
