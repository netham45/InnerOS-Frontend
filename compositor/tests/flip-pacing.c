/* The VideoOut present pacing arithmetic (src/backend/ps5/flip_pacing.h), and a replay of the two schedules it replaces/introduces
 * on a simulated vblank clock: a guest that presents 4 ms after each `done`.
 * cc -std=c11 -Wall -Wextra -Werror -I compositor/src/backend/ps5 compositor/tests/flip-pacing.c -o build/flip-pacing && build/flip-pacing */
#include "flip_pacing.h"
#include <assert.h>
#include <stdio.h>

#define MS 1000000ull
#define PERIOD_60HZ_NS 16666667ull

/* The display thread (display_thread.c) over a VideoOut that refreshes every `period`: a guest presents every `step`, up to 1 ms early or late, 3 ms before a refresh
 * (guest_clock.h), our composite takes 1 ms.  Every frame must be on screen `refreshes` after the one before, and no idle flip may come between; after the last
 * one the idle flips keep VideoOut going at about 60 a second. */
static void steady(uint64_t period, uint64_t step, unsigned refreshes)
{
    enum { FRAMES = 600 };
    const uint64_t tick = 50000, lead = 4 * MS, t0 = 1000 * MS;
    struct ps5_flip_pacing p;
    uint64_t idle_due = 0, last_present = 0, flip_at = 0, last_seen = 0, last_flip = 0;
    unsigned presented = 0, composed = 0, seen = 0, idles = 0, state = 1, queued = 0;
    int in_flight = 0, idle = 0;
    uint64_t next = t0 + 20 * period - 3 * MS, ready = 0;

    ps5_flip_pacing_init(&p, period);
    for (uint64_t t = t0; t < t0 + 20 * period + FRAMES * step + 500 * MS; t += tick) {
        if (in_flight && t >= flip_at) {
            in_flight = 0;
            last_flip = flip_at;
            ps5_flip_pacing_flip(&p, flip_at);
            if (!idle) {
                if (++seen > 10) assert(flip_at - last_seen == refreshes * period);
                last_seen = flip_at;
            }
            if (!queued) idle_due = t + (uint64_t)ps5_flip_idle_delay_ms(&p, t, lead) * MS;
        }
        if (presented < FRAMES && t >= next) {
            last_present = t;
            ready = t + MS;
            presented++;
            state = state * 1103515245u + 12345u;
            next = t0 + 20 * period + presented * step - 3 * MS + (state >> 16) % (2 * MS) - MS;
        }
        if (composed < presented && t >= ready) { composed++; queued++; }
        assert(queued <= 1);
        if (queued && !in_flight) {
            queued = 0; in_flight = 1; idle = 0;
            flip_at = t0 + ((t + MS / 10 - t0) / period + 1) * period;
        }
        if (idle_due && t >= idle_due) {
            idle_due = 0;
            if (ps5_flip_guest_active(last_present, t, p.period_ns)) {
                idle_due = t + (p.period_ns + 999999) / 1000000 * MS;
            } else if (!in_flight && !queued) {
                in_flight = 1; idle = 1;
                if (presented > 10) { assert(presented == FRAMES); idles++; }
                flip_at = t0 + ((t + MS / 10 - t0) / period + 1) * period;
            }
        }
        if (!last_flip && !in_flight) { in_flight = 1; idle = 1; flip_at = t0 + period; }
    }
    assert(seen == FRAMES);
    assert(idles >= 25 && idles <= 32);
}

int main(void)
{
    struct ps5_flip_pacing p;
    ps5_flip_pacing_init(&p, PERIOD_60HZ_NS);
    assert(ps5_flip_idle_delay_ms(&p, 123, 4 * MS) == 1);                       /* no flip yet: immediately */
    ps5_flip_pacing_flip(&p, 1000 * MS);
    /* due = last + 16.667 - 4 ms = 12.667 ms after the event; from 0.3 ms after it: 12 ms (rounded down) */
    assert(ps5_flip_idle_delay_ms(&p, 1000 * MS + MS / 3, 4 * MS) == 12);
    assert(ps5_flip_idle_delay_ms(&p, 1000 * MS + 12 * MS, 4 * MS) == 1);       /* 0.67 ms left: at least 1 */
    assert(ps5_flip_idle_delay_ms(&p, 1000 * MS + 13 * MS, 4 * MS) == 1);       /* already past the deadline: now */
    assert(ps5_flip_idle_delay_ms(&p, 1000 * MS, 20 * MS) == 1);                /* lead longer than a period degrades to "now" */

    /* the period follows the hardware: 16.6 ms completions pull it down, a long gap is not a sample */
    for (unsigned i = 1; i <= 80; i++) ps5_flip_pacing_flip(&p, 1000 * MS + i * 16600000ull);
    assert(p.period_ns > 16590000ull && p.period_ns < 16620000ull);
    const uint64_t period = p.period_ns, last = 1000 * MS + 80 * 16600000ull;
    ps5_flip_pacing_flip(&p, last + 100 * MS);                                  /* idle pause */
    assert(p.period_ns == period && p.last_flip_ns == last + 100 * MS);
    ps5_flip_pacing_flip(&p, last + 100 * MS + 33 * MS);                        /* a missed vblank is not a sample either */
    assert(p.period_ns == period);

    /* A reported 119.88 Hz mode refines using 8 ms samples, not the old 60 Hz window. */
    ps5_flip_pacing_init(&p, 8341675);
    for (unsigned i = 0; i <= 80; i++) ps5_flip_pacing_flip(&p, 1000 * MS + i * 8330000ull);
    assert(p.period_ns > 8329000ull && p.period_ns < 8331000ull);
    assert(ps5_flip_idle_delay_ms(&p, p.last_flip_ns, 4 * MS) == 12);            /* for the second refresh: 16.66 - 4 */
    steady(8341675, 8341675, 1);
    steady(8341675, 2 * 8341675, 2);                                             /* a 60 fps guest on a 120 Hz display */
    steady(16683350, 16683350, 1);
    /* A steady 25 ms stream never has an idle flip in flight at its next
     * arrival; if the stream stops, the watchdog restores hardware re-flips. */
    uint64_t guest = 1000 * MS;
    for (unsigned frame = 0; frame < 120; ++frame) {
        assert(ps5_flip_guest_active(guest, guest + 13 * MS, PERIOD_60HZ_NS));
        assert(ps5_flip_guest_active(guest, guest + 29 * MS, PERIOD_60HZ_NS));
        guest += 25 * MS;
    }
    assert(!ps5_flip_guest_active(guest, guest + 35 * MS, PERIOD_60HZ_NS));
    assert(!ps5_flip_guest_active(0, guest, PERIOD_60HZ_NS));
    assert(!ps5_flip_guest_active(guest + MS, guest, PERIOD_60HZ_NS));

    /* timing buckets: submit offset -> honoured / missed */
    struct ps5_flip_timing t;
    ps5_flip_pacing_init(&p, PERIOD_60HZ_NS);
    ps5_flip_timing_init(&t);
    ps5_flip_pacing_flip(&p, 100 * MS);
    ps5_flip_timing_submit(&t, &p, 100 * MS + 5 * MS, 0);                       /* frame at +5 ms */
    ps5_flip_timing_complete(&t, &p, 16666667ull);
    ps5_flip_pacing_flip(&p, 100 * MS + 16666667ull);
    ps5_flip_timing_submit(&t, &p, 100 * MS + 16666667ull + 15 * MS, 1);        /* idle at +15 ms: missed the vblank */
    ps5_flip_timing_complete(&t, &p, 33 * MS);
    ps5_flip_timing_complete(&t, &p, 1);                                         /* nothing in flight: ignored */
    assert(t.honored[0][2] == 1 && t.missed[1][7] == 1);
    ps5_flip_timing_submit(&t, &p, p.last_flip_ns + 500 * MS, 1);               /* offsets beyond the last bucket clamp */
    ps5_flip_timing_complete(&t, &p, 33 * MS);
    assert(t.missed[1][PS5_FLIP_TIMING_BUCKETS - 1] == 1);

    /* Replay.  Old: the idle flip is submitted at every completion; a presented frame waits for that flip to complete, is composed
     * then and shown one vblank later.  New: no idle flip until `lead` before the next vblank; a frame presented earlier is
     * composed at once and shown at the next vblank.  `done` is sent at the commit in both (zc_scanout.c output_commit). */
    const uint64_t V = PERIOD_60HZ_NS, arrive = 4 * MS, compose = 1 * MS;
    uint64_t old_visible = 0, new_visible = 0, old_done_gap = 0, new_done_gap = 0;
    {   /* old */
        uint64_t vblank = 0, frames = 0, last_visible = 0;
        uint64_t present = vblank + arrive;                                       /* first present, 4 ms after V0 */
        for (int k = 0; k < 120; k++) {
            const uint64_t commit_at = (present / V + 1) * V + compose;           /* composed at the next completion (idle flip occupies V) */
            const uint64_t visible = (commit_at / V + 1) * V;                     /* flip takes effect at the vblank after the commit */
            if (last_visible) old_visible += visible - last_visible, frames++;
            old_done_gap += commit_at - present;
            last_visible = visible;
            present = visible + arrive;                                            /* done = the flip completing; the guest takes `arrive` to present again */
        }
        old_visible /= frames; old_done_gap /= 120;
    }
    {   /* new */
        uint64_t frames = 0, last_visible = 0, present = arrive;
        uint64_t hw_busy_until = 0;                                                /* a flip in flight until this vblank */
        for (int k = 0; k < 120; k++) {
            uint64_t commit_at = present + compose;
            if (commit_at < hw_busy_until) commit_at = hw_busy_until + compose;    /* commits are refused while a flip is pending */
            const uint64_t visible = (commit_at / V + 1) * V;
            if (last_visible) new_visible += visible - last_visible, frames++;
            new_done_gap += commit_at - present;
            hw_busy_until = visible; last_visible = visible;
            present = commit_at + arrive;                                          /* done at the commit */
        }
        new_visible /= frames; new_done_gap /= 120;
    }
    printf("replay (guest presents 4 ms after done): old frame interval %.1f ms present->done %.1f ms; new frame interval %.1f ms present->done %.1f ms\n",
           (double)old_visible / 1e6, (double)old_done_gap / 1e6, (double)new_visible / 1e6, (double)new_done_gap / 1e6);
    assert(old_visible > 30 * MS && new_visible < 17 * MS);
    puts("flip pacing: PASS");
    return 0;
}
