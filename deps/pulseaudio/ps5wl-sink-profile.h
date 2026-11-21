#ifndef PS5WL_SINK_PROFILE_H
#define PS5WL_SINK_PROFILE_H
#include <errno.h>
#include <stdint.h>
#include <time.h>
#include <pulsecore/hashmap.h>
#include <pulsecore/sink-input.h>

/* This state is used only by the PS5 sink IO thread; never shared or allocated. */
enum ps5_sink_reason { PS5_SINK_RENDER, PS5_SINK_SUBMIT, PS5_SINK_POLL, PS5_SINK_REASON_COUNT };
struct ps5_sink_stamp { uint64_t wall, cpu; };
struct ps5_sink_bucket {
    uint64_t n, cpu, off, max, max_at_ms, latency[64];
};
struct ps5_sink_profile {
    uint64_t window, underruns, recoveries, submit_errors;
    bool in_underrun;
    struct ps5_sink_bucket bucket[PS5_SINK_REASON_COUNT];
};
static _Thread_local bool ps5_sink_clock_failed;
static inline uint64_t ps5_sink_clock(clockid_t id) {
    struct timespec t;
    if (ps5_sink_clock_failed) return 0;
    if (clock_gettime(id, &t)) {
        ps5_sink_clock_failed = true;
        pa_log_error("profile thread clock unavailable id=%d errno=%d; counters disabled", (int)id, errno);
        return 0;
    }
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + t.tv_nsec;
}
static inline struct ps5_sink_stamp ps5_sink_now(void) {
    return (struct ps5_sink_stamp){ ps5_sink_clock(CLOCK_MONOTONIC), ps5_sink_clock(CLOCK_THREAD_CPUTIME_ID) };
}
static inline void ps5_sink_sample(struct ps5_sink_profile *p, enum ps5_sink_reason reason,
                                   struct ps5_sink_stamp start) {
    struct ps5_sink_stamp end = ps5_sink_now();
    if (ps5_sink_clock_failed) return;
    uint64_t wall = end.wall - start.wall, cpu = end.cpu - start.cpu;
    if (cpu > wall) cpu = wall;
    struct ps5_sink_bucket *b = &p->bucket[reason];
    b->n++;
    b->cpu += cpu;
    b->off += wall - cpu;
    if (wall > b->max) { b->max = wall; b->max_at_ms = start.wall / 1000000; }
    uint64_t us = (wall + 999) / 1000;
    unsigned index = us <= 1 ? 0 : 64 - __builtin_clzll(us - 1);
    if (index > 63) index = 63;
    b->latency[index]++;
}
/* PA marks an input's actual post-playback starvation in underrun_for_sink;
 * count the transition, not every silence grain. Refill is a recovery. */
static inline void ps5_sink_check_underruns(struct ps5_sink_profile *p, pa_sink *sink) {
    pa_sink_input *input;
    void *state = NULL;
    bool active = false, starving = false;
    PA_HASHMAP_FOREACH(input, sink->thread_info.inputs, state) {
        if (!PA_SINK_INPUT_IS_LINKED(input->thread_info.state) ||
            input->thread_info.state == PA_SINK_INPUT_CORKED) continue;
        active = true;
        if (input->thread_info.underrun_for_sink) starving = true;
    }
    if (starving && !p->in_underrun) p->underruns++;
    if (active && !starving && p->in_underrun) p->recoveries++;
    p->in_underrun = starving;
}
static inline void ps5_sink_report(struct ps5_sink_profile *p, bool force) {
    uint64_t now = ps5_sink_clock(CLOCK_MONOTONIC);
    if (ps5_sink_clock_failed) return;
    if (!force && now - p->window < UINT64_C(15000000000)) return;
    static const char *const labels[] = { "render", "sceAudioOut", "rtpoll" };
    for (unsigned i = 0; i < PS5_SINK_REASON_COUNT; i++) {
        struct ps5_sink_bucket *b = &p->bucket[i];
        uint64_t rank = b->n ? (b->n / 100) * 99 + ((b->n % 100) * 99 + 99) / 100 : 0;
        if (!rank && b->n) rank = 1;
        unsigned k = 0;
        for (; k < 63 && rank > b->latency[k]; k++) rank -= b->latency[k];
        pa_log_notice("profile thread name=pulse/ps5-sink wait=%s n=%llu oncpu_ms=%llu offcpu_ms=%llu p99_ms_le=%llu max_ms=%llu max_at_ms=%llu",
                      labels[i], (unsigned long long)b->n, (unsigned long long)(b->cpu / 1000000),
                      (unsigned long long)(b->off / 1000000),
                      (unsigned long long)(b->n ? ((UINT64_C(1) << k) + 999) / 1000 : 0),
                      (unsigned long long)(b->max / 1000000), (unsigned long long)b->max_at_ms);
    }
    pa_log_notice("profile thread name=pulse/ps5-sink underruns=%llu prebuf_recoveries=%llu submit_errors=%llu",
                  (unsigned long long)p->underruns, (unsigned long long)p->recoveries,
                  (unsigned long long)p->submit_errors);
    *p = (struct ps5_sink_profile){ .window = now, .in_underrun = p->in_underrun };
}
#endif
