/* Do not take the renderer lock (virgl_lock) into an EGL call that will wait.
 *
 * gpud binds the ctx0 EGL context while it holds virgl_lock.  eglMakeCurrent takes Mesa's display mutex; when another thread sits inside the driver with
 * that mutex held (pages, a flush), the binder parks inside it with virgl_lock held and every other lock waiter queues behind it (collect-pf95b session
 * 63: virgl_proof_main at eglMakeCurrent -> _eglLockDisplay, host block workers asleep in vmwait).  Mesa patch 0109 exports ps5wl_egl_display_busy(): nonzero
 * while any thread waits for or holds a display mutex.  A binder asks it BEFORE it takes the lock:
 *   - an optional worker (the retirement proof thread, the closing client's idle poll) skips this turn and retries later;
 *   - a request that must bind waits off the lock, bounded, so the guest-lane users that need no ctx0 keep the lock while it waits.
 * A hint, not a lock: the mutex can be taken between the probe and the bind, and the unbind in virgl_end still runs under the lock.  Without the symbol
 * (a Mesa without 0109, a host build) the probe reports idle and nothing changes. */
#ifndef PS5WL_GPUD_EGL_GATE_H
#define PS5WL_GPUD_EGL_GATE_H

#include <stdbool.h>
#include <stdint.h>

/* Nonzero probe result = busy.  NULL restores the Mesa symbol lookup.  For host tests. */
void gpud_egl_gate_set_probe(int (*probe)(void));

/* True while a display mutex is held or waited for by some thread. */
bool gpud_egl_busy(void);

/* Waits (off any lock) until the display is idle or max_ms passed; returns whether it is idle now.  The wait sleeps in small steps. */
bool gpud_egl_wait_idle(unsigned max_ms);

/* Counters for the 15 s ledger: binds that skipped (optional workers) and binds that waited, with the milliseconds waited. */
struct gpud_egl_gate_stats {
    uint64_t skipped, waited, waited_ms, timed_out;
};
void gpud_egl_gate_note_skip(void);
void gpud_egl_gate_stats(struct gpud_egl_gate_stats *out);

/* The check virgl_enter makes before it takes the renderer lock for a bind: an optional (try_only) caller gets false and skips this turn while the
 * display is busy; a request waits off the lock (up to 2 s, then goes on: the bind may then wait under the lock like it always did). */
bool gpud_egl_gate_before_lock(bool try_only);

#endif
