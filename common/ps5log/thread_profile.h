#ifndef PS5WL_THREAD_PROFILE_H
#define PS5WL_THREAD_PROFILE_H

#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
#include "ps5log.h"
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

/* One owner per instance: no locks, heap allocations, or per-event logging. */
enum thread_profile_reason { TPROF_POLL, TPROF_RECV, TPROF_WORK, TPROF_REASON_COUNT };
struct thread_profile_bucket {
    uint64_t n, cpu_ns, off_ns, longest_ns, longest_at_ms;
    uint64_t latency[64];
};
struct thread_profile {
    const char *name;
    const char *const *labels;
    uint64_t window_ns, read_wall_ns, read_cpu_ns;
    struct thread_profile_bucket reason[TPROF_REASON_COUNT];
};
struct thread_profile_stamp { uint64_t wall_ns, cpu_ns; };
static _Thread_local bool thread_profile_clock_failed;

static inline uint64_t thread_profile_clock(clockid_t id)
{
    struct timespec t;
    if (thread_profile_clock_failed) return 0;
    if (clock_gettime(id, &t)) {
        thread_profile_clock_failed = true;
        ps5log("profile thread clock unavailable id=%d errno=%d; counters disabled", (int)id, errno);
        return 0;
    }
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + t.tv_nsec;
}
static inline struct thread_profile_stamp thread_profile_now(void)
{
    return (struct thread_profile_stamp){ thread_profile_clock(CLOCK_MONOTONIC),
                                        thread_profile_clock(CLOCK_THREAD_CPUTIME_ID) };
}
static inline void thread_profile_init_reasons(struct thread_profile *p, const char *name,
                                             const char *const *labels)
{
    *p = (struct thread_profile){ .name = name, .labels = labels,
                                .window_ns = thread_profile_clock(CLOCK_MONOTONIC) };
}
static inline void thread_profile_init(struct thread_profile *p, const char *name)
{
    static const char *const labels[] = { "poll", "recv", "work" };
    thread_profile_init_reasons(p, name, labels);
}
static inline void thread_profile_duration(struct thread_profile *p, enum thread_profile_reason reason,
                                         uint64_t wall, uint64_t cpu, uint64_t at_ms)
{
    if (thread_profile_clock_failed) return;
    if (cpu > wall) cpu = wall; /* CLOCK_* reads are sequential, at nanosecond granularity. */
    struct thread_profile_bucket *b = &p->reason[reason];
    b->n++;
    b->cpu_ns += cpu;
    b->off_ns += wall - cpu;
    if (wall > b->longest_ns) { b->longest_ns = wall; b->longest_at_ms = at_ms; }
    uint64_t us = (wall + 999) / 1000;
    unsigned index = us <= 1 ? 0 : 64 - __builtin_clzll(us - 1);
    if (index > 63) index = 63;
    b->latency[index]++;
}
static inline void thread_profile_add(struct thread_profile *p, enum thread_profile_reason reason,
                                    struct thread_profile_stamp start, struct thread_profile_stamp end)
{
    thread_profile_duration(p, reason, end.wall_ns - start.wall_ns, end.cpu_ns - start.cpu_ns,
                          start.wall_ns / 1000000);
}
static inline void thread_profile_work(struct thread_profile *p, struct thread_profile_stamp start,
                                     struct thread_profile_stamp end, uint64_t read_wall, uint64_t read_cpu)
{
    if (thread_profile_clock_failed) return;
    uint64_t wall = end.wall_ns - start.wall_ns - (p->read_wall_ns - read_wall);
    uint64_t cpu = end.cpu_ns - start.cpu_ns - (p->read_cpu_ns - read_cpu);
    thread_profile_duration(p, TPROF_WORK, wall, cpu, start.wall_ns / 1000000);
}
static inline void thread_profile_report(struct thread_profile *p, uint64_t now, int force)
{
    if (thread_profile_clock_failed) return;
    if (!force && now - p->window_ns < UINT64_C(15000000000)) return;
    const char *const *reasons = p->labels;
    for (unsigned i = 0; i < TPROF_REASON_COUNT; i++) {
        const struct thread_profile_bucket *b = &p->reason[i];
        uint64_t rank = b->n ? (b->n / 100) * 99 + ((b->n % 100) * 99 + 99) / 100 : 0;
        if (!rank && b->n) rank = 1;
        unsigned k = 0;
        for (; k < 63 && rank > b->latency[k]; k++) rank -= b->latency[k];
        ps5log("profile thread name=%s wait=%s n=%llu oncpu_ms=%llu offcpu_ms=%llu p99_ms_le=%llu max_ms=%llu max_at_ms=%llu",
               p->name, reasons[i], (unsigned long long)b->n,
               (unsigned long long)(b->cpu_ns / 1000000), (unsigned long long)(b->off_ns / 1000000),
               (unsigned long long)(b->n ? ((UINT64_C(1) << k) + 999) / 1000 : 0),
               (unsigned long long)(b->longest_ns / 1000000), (unsigned long long)b->longest_at_ms);
    }
    const char *name = p->name;
    const char *const *labels = p->labels;
    *p = (struct thread_profile){ .name = name, .labels = labels, .window_ns = now };
}
#else
/* Dispatch signatures accept a pointer without materializing profiling state. */
struct thread_profile;
#endif
#endif
