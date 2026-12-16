/* gpud phase histograms (compile with PS5WL_GPUD_PHASE_HIST=1; on in the CI frontend workflow, off for a bare build.py call).
 *
 * Fixed-size log2 latency histograms updated with relaxed atomics from the
 * vtest worker threads and the vrend fence callback: no lock, no allocation,
 * no host call beyond the clock gpud already reads. A reporter drains them
 * (atomic exchange to zero) once per interval, so every line is a delta.
 * Pure and header-only so the arithmetic is unit tested on the host
 * (tests/gpud-phase-hist.c); percentiles are bucket UPPER bounds, i.e. never
 * optimistic.
 *
 * Bucket i holds [2^(i-1), 2^i) microseconds (i >= 1); bucket 0 holds < 1 us;
 * the last bucket is open ended. */
#ifndef PS5WL_GPUD_PHASE_HIST_H
#define PS5WL_GPUD_PHASE_HIST_H

#include <stdatomic.h>
#include <stdint.h>

#define PH_BUCKETS 28u

struct ph_hist {
    atomic_uint_fast64_t bucket[PH_BUCKETS];
    atomic_uint_fast64_t sum_ns;
    atomic_uint_fast64_t max_ns;
};

struct ph_snapshot {
    uint64_t bucket[PH_BUCKETS];
    uint64_t n, sum_ns, max_ns;
};

static inline unsigned ph_bucket_of_ns(uint64_t ns)
{
    uint64_t us = ns / 1000u;
    unsigned i = 0;
    while (us) { i++; us >>= 1; }
    return i < PH_BUCKETS ? i : PH_BUCKETS - 1u;
}

static inline void ph_record(struct ph_hist *h, uint64_t ns)
{
    atomic_fetch_add_explicit(&h->bucket[ph_bucket_of_ns(ns)], 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&h->sum_ns, ns, memory_order_relaxed);
    uint_fast64_t seen = atomic_load_explicit(&h->max_ns, memory_order_relaxed);
    while (ns > seen &&
           !atomic_compare_exchange_weak_explicit(&h->max_ns, &seen, ns,
                                                  memory_order_relaxed, memory_order_relaxed)) {}
}

/* Drain: the snapshot is everything recorded since the previous take. */
static inline void ph_take(struct ph_hist *h, struct ph_snapshot *s)
{
    s->n = 0;
    for (unsigned i = 0; i < PH_BUCKETS; i++) {
        s->bucket[i] = atomic_exchange_explicit(&h->bucket[i], 0, memory_order_relaxed);
        s->n += s->bucket[i];
    }
    s->sum_ns = atomic_exchange_explicit(&h->sum_ns, 0, memory_order_relaxed);
    s->max_ns = atomic_exchange_explicit(&h->max_ns, 0, memory_order_relaxed);
}

/* Upper bound in microseconds of the bucket holding the pct-th percentile
 * sample (pct 1..100); 0 for an empty snapshot. */
static inline uint64_t ph_percentile_us(const struct ph_snapshot *s, unsigned pct)
{
    if (!s->n) return 0;
    uint64_t rank = (s->n * pct + 99u) / 100u; /* ceil: the rank-th smallest */
    if (rank < 1) rank = 1;
    uint64_t seen = 0;
    for (unsigned i = 0; i < PH_BUCKETS; i++) {
        seen += s->bucket[i];
        if (seen >= rank) return i == 0 ? 1u : (uint64_t)1 << i;
    }
    return (uint64_t)1 << (PH_BUCKETS - 1u);
}
#endif
