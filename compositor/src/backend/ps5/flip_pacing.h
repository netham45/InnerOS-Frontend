/* VideoOut present pacing (pure, host-tested by compositor/tests/flip-pacing.c).
 *
 * A flip submitted before a vblank takes effect at that vblank; its completion event is the vblank.  The compositor used to
 * re-flip the displayed buffer in the completion handler ("keep VideoOut alive"), occupying VideoOut for a whole interval, so a
 * guest frame presented a few ms later waited for the next completion before it was even composed and reached the screen two
 * vblanks after the previous one (30 Hz, present -> done 29.6 ms).  The idle re-flip is now submitted as LATE as possible:
 * idle_delay_ms() is the time from the completion event to a point `lead` before the next vblank.  A frame that arrives earlier is
 * composed and flipped at once for that vblank. */
#ifndef PS5WL_FLIP_PACING_H
#define PS5WL_FLIP_PACING_H

#include <stdint.h>

#define PS5_FLIP_TIMING_BUCKETS 10u       /* 2 ms wide: [0,2) ... [18,inf) */
#define PS5_FLIP_BUCKET_NS 2000000ull

struct ps5_flip_pacing {
    uint64_t period_ns;      /* vblank interval, measured between consecutive completions */
    uint64_t min_ns, max_ns; /* one-vblank sample bounds around the reported rate */
    uint64_t last_flip_ns;   /* completion event time of the flip that is on screen (0: none yet) */
};

static inline void ps5_flip_pacing_init(struct ps5_flip_pacing *p, uint64_t nominal_ns)
{
    *p = (struct ps5_flip_pacing){
        .period_ns = nominal_ns,
        .min_ns = nominal_ns - nominal_ns / 6,
        .max_ns = nominal_ns + nominal_ns / 6,
    };
}

/* A flip completed at when_ns.  Consecutive completions one vblank apart refine the period (EMA 1/8); a longer gap (idle pause,
 * missed vblank) is not a period sample. */
static inline void ps5_flip_pacing_flip(struct ps5_flip_pacing *p, uint64_t when_ns)
{
    if (p->last_flip_ns && when_ns > p->last_flip_ns) {
        const uint64_t interval = when_ns - p->last_flip_ns;
        if (interval >= p->min_ns && interval <= p->max_ns)
            p->period_ns = (p->period_ns * 7 + interval) / 8;
    }
    p->last_flip_ns = when_ns;
}
/* A guest that presented within two refresh intervals, and at least within two of a 59.94 Hz display (a 60 fps
 * game on a 120 Hz one), is actively supplying scanout frames. Do not steal the next VideoOut slot for an idle re-flip. */
#define PS5_FLIP_STREAM_NS 33366700ull
static inline int ps5_flip_guest_active(uint64_t last_present_ns, uint64_t now_ns, uint64_t period_ns)
{
    const uint64_t window = period_ns * 2 > PS5_FLIP_STREAM_NS ? period_ns * 2 : PS5_FLIP_STREAM_NS;
    return last_present_ns && now_ns >= last_present_ns && now_ns - last_present_ns < window;
}

/* The refreshes from a completion to the idle re-flip's: one, on a faster display as many as make a 60 Hz one's. Between
 * two re-flips VideoOut is then free for a new frame, and a still picture costs what it costs at 60 Hz. */
static inline unsigned ps5_flip_idle_refreshes(uint64_t period_ns)
{
    const uint64_t n = (PS5_FLIP_STREAM_NS / 2 + period_ns / 2) / period_ns;
    return n > 1 ? (unsigned)n : 1u;
}

/* Milliseconds from now_ns until the idle re-flip is due: `lead_ns` before the vblank it is for (ps5_flip_idle_refreshes after the completion at last_flip_ns).
 * At least 1 (a wl timer treats 0 as disarmed); rounded down so the flip is early rather than late. */
static inline unsigned ps5_flip_idle_delay_ms(const struct ps5_flip_pacing *p, uint64_t now_ns, uint64_t lead_ns)
{
    if (!p->last_flip_ns) return 1;
    const uint64_t span = p->period_ns * ps5_flip_idle_refreshes(p->period_ns);
    const uint64_t due = p->last_flip_ns + (span > lead_ns ? span - lead_ns : 1);
    if (now_ns >= due) return 1;
    const uint64_t ms = (due - now_ns) / 1000000ull;
    return ms ? (unsigned)ms : 1u;
}

/* Where in the interval flips were submitted and whether VideoOut still made the next vblank: the latest honoured submit offset is
 * the data the lead is tuned from. */
struct ps5_flip_timing {
    uint32_t honored[2][PS5_FLIP_TIMING_BUCKETS];   /* [idle][bucket]: completed within 1.5 periods of the previous completion */
    uint32_t missed[2][PS5_FLIP_TIMING_BUCKETS];
    uint64_t submit_offset_ns;                      /* of the flip in flight */
    int in_flight_idle;                             /* -1: none */
};

static inline void ps5_flip_timing_init(struct ps5_flip_timing *t)
{
    *t = (struct ps5_flip_timing){0};
    t->in_flight_idle = -1;
}

static inline void ps5_flip_timing_submit(struct ps5_flip_timing *t, const struct ps5_flip_pacing *p, uint64_t now_ns, int idle)
{
    t->submit_offset_ns = p->last_flip_ns && now_ns > p->last_flip_ns ? now_ns - p->last_flip_ns : 0;
    t->in_flight_idle = idle ? 1 : 0;
}

/* Call BEFORE ps5_flip_pacing_flip() updates last_flip_ns: interval_ns = completion - previous completion. */
static inline void ps5_flip_timing_complete(struct ps5_flip_timing *t, const struct ps5_flip_pacing *p, uint64_t interval_ns)
{
    if (t->in_flight_idle < 0) return;
    unsigned bucket = (unsigned)(t->submit_offset_ns / PS5_FLIP_BUCKET_NS);
    if (bucket >= PS5_FLIP_TIMING_BUCKETS) bucket = PS5_FLIP_TIMING_BUCKETS - 1;
    if (interval_ns <= p->period_ns + p->period_ns / 2) t->honored[t->in_flight_idle][bucket]++;
    else t->missed[t->in_flight_idle][bucket]++;
    t->in_flight_idle = -1;
}

#endif
