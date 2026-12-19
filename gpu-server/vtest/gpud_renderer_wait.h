/* SPDX-License-Identifier: MIT */
/* Lets a client that waits for memory (RADV's balloon wait under Zink, Mesa 0136) go on waiting without holding gpud's renderer lock (virgl_lock): the other clients of the
 * renderer, and through them the guest's control queue, are not held up by one allocation that cannot be served yet.  The wait is the allocating client's own: it keeps
 * every bit of its semantics (the same loop, the same bounds, the same demand), only the lock is let go for its length and taken back (in the lock's FIFO) before the thread
 * goes on with the GL call it was in.
 *
 * Whether the lock may be let go at this point is vrend's and the embedder's call (virgl_renderer_wait_begin: the calling thread's guest context is current and owns its GL
 * context, no query or context switch is pending, and the embedder's release hook agrees: virgl_blocking_release refuses outside the paths that armed it and while a Venus
 * read lease is open); when it is not, the wait is kept under the lock, as before, and counted.
 *
 * The decision logic lives here, over the lock and two vrend calls, so that deps/mesa/tests/radv-balloon-wait-lock.c runs the real code against the real fair lock and the
 * real wait loop of RADV. */
#ifndef GPUD_RENDERER_WAIT_H
#define GPUD_RENDERER_WAIT_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "gpud_fair_lock.h"

struct gpud_renderer_wait_stats {
    atomic_uint released;   /* waits that let the lock go */
    atomic_uint refused;    /* the lock was held here and vrend / the embedder kept it: the wait went on under the lock */
    atomic_uint unheld;     /* the calling thread did not hold the lock (a Venus ring thread, or a native span already let it go): nothing to do */
};

enum gpud_renderer_wait_verdict { GPUD_WAIT_UNHELD = -1, GPUD_WAIT_REFUSED = 0, GPUD_WAIT_RELEASED = 1 };

/* GPUD_WAIT_RELEASED: the lock is released; the caller must call gpud_renderer_wait_end() when the wait is over. */
static inline enum gpud_renderer_wait_verdict gpud_renderer_wait_begin(struct gpud_fair_lock *lock, bool (*vrend_begin)(void), struct gpud_renderer_wait_stats *stats)
{
    pthread_t owner;
    uint64_t since;
    unsigned waiting;
    /* Only the holder may let it go; a thread that does not hold it (its draw span released it, or it never took it) must not touch it. */
    if (!gpud_fair_owner(lock, &owner, &since, &waiting) || !pthread_equal(owner, pthread_self())) {
        atomic_fetch_add_explicit(&stats->unheld, 1, memory_order_relaxed);
        return GPUD_WAIT_UNHELD;
    }
    if (!vrend_begin()) {
        atomic_fetch_add_explicit(&stats->refused, 1, memory_order_relaxed);
        return GPUD_WAIT_REFUSED;
    }
    atomic_fetch_add_explicit(&stats->released, 1, memory_order_relaxed);
    return GPUD_WAIT_RELEASED;
}

/* Takes the lock back (vrend's reacquire hook: the same FIFO as every other acquisition). */
static inline void gpud_renderer_wait_end(void (*vrend_end)(void))
{
    vrend_end();
}

#endif
