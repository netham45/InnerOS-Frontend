/* Unit test of the phase histogram arithmetic.
 * cc -std=c11 -Wall -Wextra -Werror -pthread -Igpu-server/vtest -o build/gpud/gpud-phase-hist \
 *    gpu-server/tests/gpud-phase-hist.c && build/gpud/gpud-phase-hist
 * Injection: known samples, checked against an independent sort-based
 * reference (the percentile bucket must contain the exact percentile).
 * Mutation: build the same test against a copy of the header with one rule changed
 * (e.g. the log2 shift) and it must abort; see DESIGN.md (phase histograms).
 */
#include "gpud_phase_hist.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

static int cmp(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
static uint64_t exact_pct_ns(uint64_t *v, size_t n, unsigned pct)
{
    qsort(v, n, sizeof(*v), cmp);
    size_t rank = (n * pct + 99) / 100;
    return v[rank ? rank - 1 : 0];
}
static struct ph_hist shared;
static void *hammer(void *unused)
{
    (void)unused;
    for (unsigned i = 0; i < 100000; i++) ph_record(&shared, 5000u + (i % 7) * 1000u);
    return NULL;
}

int main(void)
{
    /* Bucket boundaries: [0,1us) -> 0, [1,2) -> 1, [2,4) -> 2, 1023us -> 10, 1024us -> 11. */
    assert(ph_bucket_of_ns(0) == 0 && ph_bucket_of_ns(999) == 0);
    assert(ph_bucket_of_ns(1000) == 1 && ph_bucket_of_ns(1999) == 1);
    assert(ph_bucket_of_ns(2000) == 2 && ph_bucket_of_ns(3999) == 2 && ph_bucket_of_ns(4000) == 3);
    assert(ph_bucket_of_ns(1023u * 1000) == 10 && ph_bucket_of_ns(1024u * 1000) == 11);
    assert(ph_bucket_of_ns(UINT64_MAX) == PH_BUCKETS - 1);

    /* Injected plateau: 1000 frames of ~5.6 ms, 20 outliers at 40 ms, one 3 s stall. */
    struct ph_hist h = {0};
    uint64_t ref[1021], n = 0;
    for (unsigned i = 0; i < 1000; i++) { ref[n] = 5400000u + (i % 5) * 100000u; ph_record(&h, ref[n++]); }
    for (unsigned i = 0; i < 20; i++) { ref[n] = 40000000u + i * 1000u; ph_record(&h, ref[n++]); }
    ref[n] = 3000000000ull; ph_record(&h, ref[n++]);
    struct ph_snapshot s;
    ph_take(&h, &s);
    assert(s.n == n && s.max_ns == 3000000000ull);
    uint64_t sum = 0;
    for (size_t i = 0; i < n; i++) sum += ref[i];
    assert(s.sum_ns == sum);
    static const unsigned pcts[] = {1, 50, 90, 95, 99, 100};
    for (unsigned k = 0; k < sizeof(pcts) / sizeof(pcts[0]); k++) {
        uint64_t want_ns = exact_pct_ns(ref, n, pcts[k]);
        uint64_t got_us = ph_percentile_us(&s, pcts[k]);
        /* the reported upper bound contains the exact value and is within one bucket (2x) of it */
        assert(got_us * 1000 > want_ns && got_us * 1000 <= want_ns * 2 + 1000);
    }
    assert(ph_percentile_us(&s, 50) == 8192);                  /* 5.4-5.8 ms -> bucket [4096, 8192) us */
    assert(ph_percentile_us(&s, 99) == 65536 || ph_percentile_us(&s, 99) == 8192);

    /* A take drains: the next interval starts from zero. */
    ph_take(&h, &s);
    assert(s.n == 0 && s.sum_ns == 0 && s.max_ns == 0 && ph_percentile_us(&s, 50) == 0);

    /* Single sample and the all-in-one-bucket cases. */
    ph_record(&h, 700);                                          /* 0.7 us */
    ph_take(&h, &s);
    assert(s.n == 1 && ph_percentile_us(&s, 50) == 1 && ph_percentile_us(&s, 100) == 1);

    /* Concurrent recorders lose nothing (relaxed atomics, no lock). */
    pthread_t t[4];
    for (unsigned i = 0; i < 4; i++) assert(!pthread_create(&t[i], NULL, hammer, NULL));
    for (unsigned i = 0; i < 4; i++) pthread_join(t[i], NULL);
    ph_take(&shared, &s);
    assert(s.n == 400000 && s.max_ns == 11000);
    puts("gpud-phase-hist PASS");
    return 0;
}
