#ifndef PS5WL_SAFETY_PHASE_H
#define PS5WL_SAFETY_PHASE_H

#include <stdbool.h>
#include <stdatomic.h>

/* The watchdog may close VideoOut at a deadline, but it must not terminate
 * the foreground app while its startup worker still owns an in-flight BOOT.
 * A single CAS makes the worker-completion/deadline race unambiguous. */
enum ps5wl_startup_state {
    PS5WL_STARTUP_IDLE,
    PS5WL_STARTUP_ACTIVE,
    PS5WL_STARTUP_DEFERRED,
};
static inline bool ps5wl_safety_defer_exit(_Atomic int *startup_state) {
    int expected = PS5WL_STARTUP_ACTIVE;
    return atomic_compare_exchange_strong_explicit(
        startup_state, &expected, PS5WL_STARTUP_DEFERRED,
        memory_order_acq_rel, memory_order_acquire) ||
        expected == PS5WL_STARTUP_DEFERRED;
}
/* A cold BOOT is given its full validation interval while printk makes
 * progress. Three silent minutes (or fifteen minutes total) requests an
 * app-owned HALT rather than letting process exit free live donated RAM. */
static inline bool ps5wl_safety_boot_abort_due(long now_ms,
                                               long boot_begin_ms,
                                               long last_printk_ms) {
    return now_ms - boot_begin_ms >= 900000 ||
           now_ms - last_printk_ms >= 180000;
}
/* A startup lease may shorten, never extend, an existing validation deadline.
 * Zero denotes an unbounded normal-mode deadline. */
static inline long ps5wl_safety_phase_until(long now_ms, unsigned timeout_ms,
                                            long validation_deadline_ms) {
    long until = now_ms + (long)timeout_ms;
    if (validation_deadline_ms != 0 && validation_deadline_ms < until)
        until = validation_deadline_ms;
    return until;
}

#endif
