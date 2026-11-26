/* The RAMMAP library's arena first-fit search with the lowest-free hint and
 * byte skipping must answer exactly like a plain scan from granule 0, through
 * random attach/release/block sequences (g44: thousands of live resources made
 * every attach walk the whole arena). The library source is included so its
 * static helpers are tested as shipped.
 * cc -std=gnu11 -O1 -g -Wall -Wextra -Ibuild/ps5/session-inputs/abi -Ibuild/ps5/session-inputs/app \
 *    compositor/tests/rammap-arena-first-fit.c -o build/host/rammap-arena-first-fit */
#include "ps5wl_rammap.c"
#include <stdio.h>
#include <stdlib.h>

static long reference_find(const struct ps5wl_rammap_budget *b, unsigned long n)
{
    unsigned long i, run = 0, start = 0;
    for (i = 0; i < PS5WL_RAMMAP_GRANULES; i++) {
        if (BIT(b->busy, i) || BIT(b->blocked, i)) { run = 0; continue; }
        if (run == 0) start = i;
        if (++run == n) return (long)start;
    }
    return -1;
}

static unsigned long long state = 88172645463325252ull;
static unsigned long rnd(unsigned long m) { state ^= state << 13; state ^= state >> 7; state ^= state << 17; return (unsigned long)(state % m); }

int main(void)
{
    static struct ps5wl_rammap_budget b;
    struct { unsigned long g, n; } live[20000];
    unsigned nlive = 0, checks = 0;

    for (unsigned step = 0; step < 200000; step++) {
        unsigned op = (unsigned)rnd(10);
        if (op < 6 || nlive == 0) {                         /* attach a resource of 1..70 granules */
            unsigned long n = 1 + (rnd(4) ? rnd(5) : rnd(70));
            long want = reference_find(&b, n), got = arena_find(&b, n);
            checks++;
            if (want != got) { fprintf(stderr, "step %u n=%lu want %ld got %ld low=%lu\n", step, n, want, got, b.arena_low); return 1; }
            if (got >= 0 && nlive < 20000) {
                arena_charge(&b, (unsigned long)got, n);
                live[nlive].g = (unsigned long)got; live[nlive].n = n; nlive++;
            }
        } else if (op < 9) {                                /* release a random resource */
            unsigned i = (unsigned)rnd(nlive);
            arena_release(&b, b.arena + live[i].g * 0x4000ull, live[i].n * 0x4000ull);
            live[i] = live[--nlive];
        } else {                                            /* something else owns a granule (RAMMAP -EEXIST): blocked for good */
            unsigned long g = rnd(PS5WL_RAMMAP_GRANULES);
            if (!BIT(b.busy, g)) BIT_SET(b.blocked, g);
        }
        if (step % 5000 == 0) {                             /* the hint is only ever a lower bound */
            for (unsigned long i = 0; i < b.arena_low && i < PS5WL_RAMMAP_GRANULES; i++)
                if (!BIT(b.busy, i) && !BIT(b.blocked, i)) { fprintf(stderr, "arena_low=%lu skips free granule %lu\n", b.arena_low, i); return 1; }
        }
        if (step == 100000)                                 /* fill the front so the hint has to move far */
            for (unsigned long g = 0; g < 60000 && nlive < 19000; g += 3) {
                if (BIT(b.busy, g) || BIT(b.blocked, g)) continue;
                arena_charge(&b, g, 1); live[nlive].g = g; live[nlive].n = 1; nlive++;
            }
    }
    printf("rammap arena first-fit with hint == plain scan over %u randomized checks (live %u, low %lu)\n", checks, nlive, b.arena_low);
    return 0;
}
