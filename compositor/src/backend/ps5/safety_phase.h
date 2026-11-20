#ifndef PS5WL_SAFETY_PHASE_H
#define PS5WL_SAFETY_PHASE_H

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
