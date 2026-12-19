#define _GNU_SOURCE 1
#include "venus_metrics.h"
#include "venus_place.h"

#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* venus_metrics.h's non-x86 fallback and nothing else of venus_metrics.c is used here. */
uint64_t venus_mono_ns(void) { return 0; }

static unsigned popcount(uint64_t v)
{
    unsigned n = 0;
    for (; v; v &= v - 1) n++;
    return n;
}

static void test_parse(void)
{
    struct venus_place_config c;
    assert(venus_place_parse(NULL, &c) && !c.mask[0] && !c.mask[1] && !c.automatic[0] && !c.automatic[1]);
    assert(venus_place_parse("", &c) && !c.automatic[0]);
    assert(venus_place_parse("ring=auto workers=auto", &c) && c.automatic[VENUS_PLACE_RING] && c.automatic[VENUS_PLACE_WORKER]);
    assert(venus_place_parse("ring=0xc000,workers=0x3c00\n", &c) && c.mask[VENUS_PLACE_RING] == 0xc000 && c.mask[VENUS_PLACE_WORKER] == 0x3c00 &&
           !c.automatic[0]);
    assert(venus_place_parse("ring=49152", &c) && c.mask[VENUS_PLACE_RING] == 49152);
    /* the last word for a role wins, off clears */
    assert(venus_place_parse("ring=auto ring=0x30", &c) && !c.automatic[VENUS_PLACE_RING] && c.mask[VENUS_PLACE_RING] == 0x30);
    assert(venus_place_parse("ring=0x30 ring=off", &c) && !c.mask[VENUS_PLACE_RING]);
    /* refused whole, and the result is all off */
    const char *bad[] = { "ring", "ring=", "ring=zz", "ring=0x", "ring=0x30junk", "wokers=1", "ring=1 other=2", "ring=-1x" };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        c.mask[0] = 99;
        assert(!venus_place_parse(bad[i], &c));
        assert(!c.mask[0] && !c.mask[1] && !c.automatic[0] && !c.automatic[1]);
    }
}

static void test_pairs_exact(void)
{
    /* Game CPUs 0-12 less the gated 9 and 11 (the pool): the pairs are (6,7) (4,5) (2,3) (0,1); 8, 10 and 12 have no partner in it */
    assert(venus_place_pairs(0x15ff, 0, 1) == 0x00c0);
    assert(venus_place_pairs(0x15ff, 1, 2) == 0x003c);
    assert(venus_place_pairs(0x15ff, 0, 4) == 0x00ff);
    assert(venus_place_pairs(0x15ff, 4, 4) == 0);
    /* a pair needs both CPUs */
    assert(venus_place_pairs(0x15ff & ~0x40u, 0, 1) == 0x0030);
    /* the system CPUs 13-15 never make a pair, whatever the set says: (12,13) and (14,15) each hold one */
    assert(venus_place_pairs(0xffff, 0, 1) == 0x0c00 /* (10,11) */ && venus_place_pairs(0xe000, 0, 4) == 0);
    assert(venus_place_pairs(0x3000, 0, 1) == 0 && venus_place_pairs(0xc000, 0, 1) == 0);
    assert(venus_place_pairs(0, 0, 4) == 0);
}

static void expect(const struct venus_place_config *c, enum venus_place_role role, uint64_t current, enum venus_place_verdict v, uint64_t request)
{
    const struct venus_place_decision d = venus_place_decide(c, role, current);
    if (d.verdict != v || (v == PLACE_REQUEST && d.request != request)) {
        fprintf(stderr, "decide(role %d, current %llx): verdict %d request %llx, wanted %d %llx\n", role, (unsigned long long)current, d.verdict,
                (unsigned long long)d.request, v, (unsigned long long)request);
        abort();
    }
}

static void test_decide(void)
{
    struct venus_place_config off = {0}, aut = {0}, expl = {0};
    aut.automatic[0] = aut.automatic[1] = true;
    expl.mask[0] = 0x00c0;
    expl.mask[1] = 0x003c;
    const uint64_t game = 0x1fff;
    expect(&off, VENUS_PLACE_RING, game, PLACE_OFF, 0);
    expect(&off, VENUS_PLACE_WORKER, 0, PLACE_OFF, 0); /* off wins over an unreadable set: nothing is asked, nothing to report */
    expect(&aut, VENUS_PLACE_RING, 0, PLACE_NO_SET, 0);
    /* auto without a map: the ring takes the highest pair, the workers the two below, never 9 or 11 (the class gate), never 13-15 */
    expect(&aut, VENUS_PLACE_RING, game, PLACE_REQUEST, 0x00c0);
    expect(&aut, VENUS_PLACE_WORKER, game, PLACE_REQUEST, 0x003c);
    expect(&aut, VENUS_PLACE_RING, 0xffff, PLACE_REQUEST, 0x00c0);
    expect(&aut, VENUS_PLACE_RING, 0x1fff & ~0x80u, PLACE_REQUEST, 0x0030);   /* 7 gone: (4,5) */
    expect(&aut, VENUS_PLACE_RING, 0xe000, PLACE_EMPTY, 0);                    /* only the system CPUs */
    expect(&aut, VENUS_PLACE_RING, 0x0a00, PLACE_EMPTY, 0);                    /* only the gated ones: no pair left to choose from */
    expect(&aut, VENUS_PLACE_RING, 0x0f00, PLACE_EMPTY, 0);                    /* (8,9) and (10,11) each hold a gated CPU: not offered */
    expect(&aut, VENUS_PLACE_RING, 0x0f00 | 0x0003, PLACE_REQUEST, 0x0003);    /* (0,1) is clean */
    expect(&aut, VENUS_PLACE_WORKER, 0x00c0, PLACE_EMPTY, 0);                  /* the ring's pair is the only one: none below it */
    /* explicit: the request is cut to what the thread has, minus the system CPUs */
    expect(&expl, VENUS_PLACE_RING, game, PLACE_REQUEST, 0x00c0);
    expect(&expl, VENUS_PLACE_RING, 0x00c0, PLACE_SAME, 0x00c0);
    expect(&expl, VENUS_PLACE_RING, 0x0040, PLACE_TOO_FEW, 0x0040);            /* one CPU of the two is all it may use */
    expect(&expl, VENUS_PLACE_RING, 0x0f00, PLACE_EMPTY, 0);
    struct venus_place_config sys = {0};
    sys.mask[0] = 0xe000 | 0x00c0;
    expect(&sys, VENUS_PLACE_RING, 0xffff, PLACE_REQUEST, 0x00c0);
    sys.mask[0] = 0xe000 | 0x0040;
    expect(&sys, VENUS_PLACE_RING, 0xffff, PLACE_TOO_FEW, 0x0040);
    sys.mask[0] = 0xe000;
    expect(&sys, VENUS_PLACE_RING, 0xffff, PLACE_EMPTY, 0);
    /* a request is never wider than the thread's set: this one has CPU 14, a system CPU the request may not keep */
    sys.mask[0] = 0xffff;
    const struct venus_place_decision d = venus_place_decide(&sys, VENUS_PLACE_RING, 0x7ffc);
    assert(d.verdict == PLACE_REQUEST && d.request == 0x1ffc && (d.request & ~UINT64_C(0x7ffc)) == 0 && !(d.request & 0xe000));
    assert(venus_place_decide(&sys, (enum venus_place_role)7, 0xffff).verdict == PLACE_OFF);
}

/* The real call, in a thread of its own so the test's main thread keeps its set. Needs a Linux box with more than 6 CPUs it may use. */
struct apply_arg { int ran; uint64_t before, after_ring, after_refuse, after_auto, after_workers, aux_cpu, sched_cpu; };

static void *apply_thread(void *p)
{
    struct apply_arg *a = p;
    size_t size;
    uint64_t cur;
    if (!venus_place_get(&cur, &size) || popcount(cur & ~(uint64_t)VENUS_PLACE_SYSTEM_CPUS) < 6) return NULL;
    a->ran = 1;
    a->before = cur;
    /* the two highest allowed CPUs past the system ones */
    uint64_t usable = cur & ~(uint64_t)VENUS_PLACE_SYSTEM_CPUS, two = 0;
    for (int i = 63; i >= 0 && popcount(two) < 2; i--)
        if (usable & (UINT64_C(1) << i)) two |= UINT64_C(1) << i;
    struct venus_place_config c = {0};
    c.mask[VENUS_PLACE_RING] = two | VENUS_PLACE_SYSTEM_CPUS; /* the system CPUs in the request are dropped */
    venus_place_configure(&c);
    venus_place_apply(VENUS_PLACE_RING, 0);
    venus_place_get(&a->after_ring, &size);

    /* a request that would leave one CPU, or none, changes nothing */
    uint64_t one = two & -two;
    c.mask[VENUS_PLACE_RING] = one;
    venus_place_configure(&c);
    venus_place_apply(VENUS_PLACE_RING, 0);
    venus_place_get(&a->after_refuse, &size);

    /* where this thread now runs is in the set it asked for, and rdtscp says the same as the kernel */
    struct venus_place_cpu here = venus_place_cpu_here();
    a->aux_cpu = here.aux;
    a->sched_cpu = (uint64_t)sched_getcpu();

    /* widening is refused: ask for everything it had before */
    c.mask[VENUS_PLACE_RING] = cur;
    venus_place_configure(&c);
    venus_place_apply(VENUS_PLACE_RING, 0);
    uint64_t now;
    venus_place_get(&now, &size);
    a->after_auto = now;

    /* the workers' role takes its own mask, narrower again */
    c.mask[VENUS_PLACE_WORKER] = two;
    venus_place_configure(&c);
    venus_place_apply(VENUS_PLACE_WORKER, 3);
    venus_place_get(&a->after_workers, &size);
    return NULL;
}

static void test_apply(void)
{
    struct apply_arg a = {0};
    pthread_t t;
    assert(!pthread_create(&t, NULL, apply_thread, &a));
    assert(!pthread_join(t, NULL));
    if (!a.ran) {
        puts("venus-place: skipped the real affinity calls (fewer than 6 usable CPUs)");
        return;
    }
    uint64_t usable = a.before & ~(uint64_t)VENUS_PLACE_SYSTEM_CPUS, two = 0;
    for (int i = 63; i >= 0 && popcount(two) < 2; i--)
        if (usable & (UINT64_C(1) << i)) two |= UINT64_C(1) << i;
    assert(a.after_ring == two);                 /* narrowed to the two, the system bits dropped */
    assert(a.after_refuse == two);               /* one CPU: refused, the set stays */
    assert(a.aux_cpu == a.sched_cpu && (two >> a.sched_cpu & 1));
    assert(a.after_auto == two);                 /* a wider request than the current set is cut to it: nothing to do */
    assert(a.after_workers == two);              /* same set: nothing asked */
    printf("venus-place: applied %llx to a thread that had %llx, kept it against a one-CPU and a wider request\n",
           (unsigned long long)two, (unsigned long long)a.before);
}

static void test_tally(void)
{
    static struct venus_metrics m;
    memset(&m, 0, sizeof(m));
    unsigned cpu = 99;
    const uint64_t t0 = venus_tick_cpu(&cpu);
    const uint64_t t1 = venus_tick_cpu(&cpu);
    assert(t1 >= t0);
#if defined(__x86_64__)
    assert(cpu == (unsigned)sched_getcpu());
#endif
    venus_cpu_note(&m, 3, 100, 2048);
    venus_cpu_note(&m, 3, 50, 1024);
    venus_cpu_note(&m, VENUS_CPU_SLOTS - 1, 7, 1);
    venus_cpu_note(&m, 4000, 9, 2); /* past the table: the last slot */
    assert(m.cpu[3].batches == 2 && m.cpu[3].ticks == 150 && m.cpu[3].bytes == 3072);
    assert(m.cpu[VENUS_CPU_SLOTS - 1].batches == 2 && m.cpu[VENUS_CPU_SLOTS - 1].ticks == 16 && m.cpu[VENUS_CPU_SLOTS - 1].bytes == 3);
}

/* ---- the topology rule ---- */

static unsigned ccx_halves(unsigned cpu) { return cpu / 8; }                  /* the console, as the numbering suggests: CCX 0 = 0-7, CCX 1 = 8-15 */
static unsigned ccx_by_core(unsigned cpu) { return (cpu / 2) & 1; }          /* cores alternate between the CCXs */
static unsigned ccx_reversed(unsigned cpu) { return 1 - cpu / 8; }           /* the ids the other way round */
static unsigned ccx_thirds(unsigned cpu) { return cpu < 6 ? 0 : cpu < 12 ? 1 : 2; }

static void make_topo(struct venus_topo *t, unsigned cpus, unsigned threads, unsigned (*ccx_of)(unsigned))
{
    memset(t, 0, sizeof(*t));
    for (unsigned cpu = 0; cpu < cpus; cpu++)
        t->cpu[cpu] = (struct venus_topo_cpu){ true, (uint8_t)cpu, (uint8_t)(cpu * 2), (uint8_t)(cpu / threads), (uint8_t)ccx_of(cpu), 0, 8 };
}

static void test_topology(void)
{
    struct venus_topo t;
    struct venus_place_config aut = {0}, ccx = {0};
    aut.automatic[0] = aut.automatic[1] = true;
    ccx.whole_ccx[0] = ccx.whole_ccx[1] = true;
    const uint64_t game = 0x1fff;

    /* the console: CCX 1 is CPUs 0-7 (APIC id 15 - n), CCX 0 is 8-15; the pool is 0-12 less the gated 9 and 11, so CCX 1 has eight CPUs and CCX 0 three */
    make_topo(&t, 16, 2, ccx_reversed);
    aut.topo = ccx.topo = &t;
    expect(&aut, VENUS_PLACE_RING, game, PLACE_REQUEST, 0x00c0);
    expect(&aut, VENUS_PLACE_WORKER, game, PLACE_REQUEST, 0x003c);
    expect(&ccx, VENUS_PLACE_RING, game, PLACE_REQUEST, 0x00ff);
    expect(&ccx, VENUS_PLACE_WORKER, game, PLACE_REQUEST, 0x00ff);

    /* the map decides, not the numbering: with the CCXs alternating by core, the ring and the workers still share one */
    struct { const char *what; unsigned cpus, threads; unsigned (*ccx_of)(unsigned); } layouts[] = {
        { "halves", 16, 2, ccx_halves }, { "alternating cores", 16, 2, ccx_by_core }, { "reversed ids", 16, 2, ccx_reversed },
        { "no SMT", 16, 1, ccx_halves }, { "no SMT alternating", 16, 1, ccx_by_core }, { "three CCXs", 16, 2, ccx_thirds },
    };
    const uint64_t sets[] = { 0x1fff, 0xffff, 0x1fff & ~UINT64_C(0x00c0), 0x0fff, 0x1f08, 0x1fff & ~UINT64_C(0x00ff), 0x1ff0 };
    for (unsigned l = 0; l < sizeof(layouts) / sizeof(layouts[0]); l++) {
        make_topo(&t, layouts[l].cpus, layouts[l].threads, layouts[l].ccx_of);
        for (unsigned s = 0; s < sizeof(sets) / sizeof(sets[0]); s++) {
            const uint64_t pool = sets[s] & ~(uint64_t)VENUS_PLACE_SYSTEM_CPUS & ~(uint64_t)VENUS_PLACE_GATED_CPUS;
            struct venus_place_auto a;
            if (!venus_place_auto(&t, pool, &a)) { assert(!pool); continue; }
            assert(a.ring && a.workers);
            assert((a.ring | a.workers) == ((a.ring | a.workers) & a.ccx_set) && (a.ccx_set & ~pool) == 0);
            for (unsigned cpu = 0; cpu < 16; cpu++)
                if ((a.ring | a.workers | a.ccx_set) >> cpu & 1) assert(t.cpu[cpu].ccx == a.ccx);
            /* it is the CCX with the most CPUs of the pool (a tie: the higher id) */
            unsigned best = 0, best_n = 0;
            for (unsigned id = 0; id < 4; id++) {
                unsigned n = 0;
                for (unsigned cpu = 0; cpu < 16; cpu++) n += (pool >> cpu & 1) && t.cpu[cpu].ccx == id;
                if (n && n >= best_n) { best = id; best_n = n; }
            }
            assert(a.ccx == best && popcount(a.ccx_set) == best_n);
            /* the ring has a whole core (two CPUs, or two cores without SMT) and the same core never sits in both */
            /* the ring has a whole core (two CPUs, or two cores without SMT); the workers take other cores while the CCX has any */
            assert(popcount(a.ring) >= 2 || popcount(a.ccx_set) < 2);
            if (popcount(a.ccx_set) > popcount(a.ring)) assert((a.ring & a.workers) == 0);
            /* and decide() returns exactly that to a thread that has the whole set */
            struct venus_place_config c = {0};
            c.automatic[0] = c.automatic[1] = true;
            c.topo = &t;
            const struct venus_place_decision r = venus_place_decide(&c, VENUS_PLACE_RING, sets[s]);
            assert(r.verdict == PLACE_TOO_FEW || r.verdict == PLACE_SAME || (r.verdict == PLACE_REQUEST && r.request == a.ring));
            assert((r.verdict == PLACE_TOO_FEW) == (popcount(a.ring) < VENUS_PLACE_MIN_CPUS));
        }
    }

    /* a CPU of the pool the map does not know: no placement by a partial map, the old guess instead */
    make_topo(&t, 16, 2, ccx_reversed);
    t.cpu[5].valid = false;
    aut.topo = &t;
    struct venus_place_auto a;
    assert(!venus_place_auto(&t, 0x15ff, &a));
    expect(&aut, VENUS_PLACE_RING, game, PLACE_REQUEST, 0x00c0);   /* the guess */
    expect(&ccx, VENUS_PLACE_RING, game, PLACE_REQUEST, 0x00ff);    /* `ccx` guesses the console's CCX of CPUs 0-7 */
    aut.topo = NULL;
    assert(!venus_place_auto(NULL, game, &a) && !venus_place_auto(&t, 0, &a));

    /* an unknown CCX id (a CPU with no L3 leaf) is as unknown as a missing CPU */
    make_topo(&t, 16, 2, ccx_halves);
    t.cpu[10].ccx = VENUS_TOPO_NONE;
    assert(!venus_place_auto(&t, 0xff00, &a));

    /* the thread's own set bounds it: only CCX 0's Game CPUs left (8, 10, 12: 9 and 11 gated) -> they are the pool, three cores of one CPU each */
    make_topo(&t, 16, 2, ccx_reversed);
    aut.topo = &t;
    expect(&aut, VENUS_PLACE_RING, 0x1f00, PLACE_REQUEST, 0x1400);   /* the ring gets the first two of them (12, 10) */
    expect(&aut, VENUS_PLACE_WORKER, 0x1f00, PLACE_TOO_FEW, 0x0100); /* and the workers the one core left */
}

static void test_switch(void)
{
    struct venus_place_config c;
    /* the kill switch, bare or per role, and the bare words */
    assert(venus_place_parse("off", &c) && !c.automatic[0] && !c.automatic[1] && !c.whole_ccx[0] && !c.whole_ccx[1] && !c.mask[0]);
    expect(&c, VENUS_PLACE_RING, 0xfff8, PLACE_OFF, 0);
    expect(&c, VENUS_PLACE_WORKER, 0xfff8, PLACE_OFF, 0);
    assert(venus_place_parse("auto", &c) && c.automatic[0] && c.automatic[1] && !c.whole_ccx[0]);
    assert(venus_place_parse("ccx", &c) && c.whole_ccx[0] && c.whole_ccx[1] && !c.automatic[0]);
    assert(venus_place_parse("ring=ccx workers=auto", &c) && c.whole_ccx[0] && !c.automatic[0] && c.automatic[1] && !c.whole_ccx[1]);
    assert(venus_place_parse("auto ring=off", &c) && !c.automatic[0] && c.automatic[1]);
    assert(venus_place_parse("ring=ccx ring=0x30", &c) && !c.whole_ccx[0] && c.mask[0] == 0x30);
    assert(!venus_place_parse("auto ccxs", &c) && !c.automatic[0]);
}

static void test_residency(void)
{
    struct venus_place_tally t;
    memset(&t, 0, sizeof(t));
    struct venus_topo topo;
    make_topo(&topo, 16, 2, ccx_halves);
    for (unsigned cpu = 0; cpu < 16; cpu++) venus_topo_set(cpu, topo.cpu[cpu].ccx);
    /* 14 14 15 (same core pair), 7 (CCX 0: crossed), 14 (crossed back), 14 */
    static const unsigned seq[] = { 14, 14, 15, 7, 14, 14 };
    for (unsigned i = 0; i < sizeof(seq) / sizeof(seq[0]); i++) venus_place_tally_note(&t, seq[i]);
    assert(t.samples == 6 && t.migrations == 3 && t.cross_ccx == 2 && t.unknown == 0 && t.ccx[1] == 5 && t.ccx[0] == 1);
    /* a CPU that is not in the map counts as unknown and never as a crossing */
    venus_topo_set(20, VENUS_TOPO_NONE);
    venus_place_tally_note(&t, 20);
    venus_place_tally_note(&t, 14);
    assert(t.migrations == 5 && t.cross_ccx == 2 && t.unknown == 1);
    char text[240];
    venus_place_tally_format(&t, 2.0, text, sizeof(text));
    assert(strstr(text, "migrations=5 (2.50/s)") && strstr(text, "cross_ccx=2 (40.0% of migrations)") && strstr(text, "ccx=0:1,1:6") && strstr(text, "unknown_ccx=1"));
    struct venus_place_tally snap, sum;
    venus_place_tally_snapshot(&t, &snap);
    assert(snap.samples == t.samples && snap.cross_ccx == 2 && !snap.last_plus1);
    memset(&sum, 0, sizeof(sum));
    venus_place_tally_add(&sum, &snap);
    venus_place_tally_add(&sum, &snap);
    assert(sum.samples == 2 * t.samples && sum.migrations == 10 && sum.ccx[1] == 12);
    /* the ring's per-batch note goes through the same tally */
    static struct venus_metrics m;
    memset(&m, 0, sizeof(m));
    venus_cpu_note(&m, 14, 10, 1);
    venus_cpu_note(&m, 7, 10, 1);
    venus_cpu_note(&m, 7, 10, 1);
    assert(m.place.samples == 3 && m.place.migrations == 1 && m.place.cross_ccx == 1);
    for (unsigned cpu = 0; cpu < 24; cpu++) venus_topo_set(cpu, VENUS_TOPO_NONE);
}

/* The probe against this machine: every CPU it answers for says its own number, and two CPUs share a CCX exactly when the kernel says they share an L3. */
static void test_probe(void)
{
    uint64_t cur;
    size_t size;
    if (!venus_place_get(&cur, &size)) { puts("venus-place: probe skipped (no CPU set)"); return; }
    struct venus_topo topo;
    unsigned mismatches = 99;
    if (!venus_place_probe(cur, &topo, &mismatches)) { puts("venus-place: probe skipped (no CPUID topology leaves or the helper did not finish)"); return; }
    assert(mismatches == 0);
    {
        struct venus_topo again;
        unsigned more;
        assert(!venus_place_probe(cur, &again, &more)); /* once per process */
    }
    unsigned answered = 0;
    for (unsigned cpu = 0; cpu < 64; cpu++) {
        if (!topo.cpu[cpu].valid) continue;
        answered++;
        assert(topo.cpu[cpu].aux == cpu && venus_topo_ccx(cpu) == topo.cpu[cpu].ccx);
    }
    assert(answered >= 1 && answered <= popcount(cur));
    unsigned compared = 0, checked_sysfs = 0;
    for (unsigned a = 0; a < 64; a++) {
        if (!topo.cpu[a].valid || topo.cpu[a].ccx == VENUS_TOPO_NONE) continue;
        char path[96], list[256] = "";
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%u/cache/index3/shared_cpu_list", a);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        if (!fgets(list, sizeof(list), f)) { fclose(f); continue; }
        fclose(f);
        checked_sysfs++;
        /* the kernel's list of the CPUs that share cpu a's L3: "0-7,16-23" */
        uint64_t shared = 0;
        for (char *p = list; *p;) {
            char *end;
            const unsigned lo = (unsigned)strtoul(p, &end, 10);
            unsigned hi = lo;
            if (*end == '-') hi = (unsigned)strtoul(end + 1, &end, 10);
            for (unsigned i = lo; i <= hi && i < 64; i++) shared |= UINT64_C(1) << i;
            if (*end != ',') break; /* the list ends at a newline or the end of the text */
            p = end + 1;
        }
        for (unsigned b = 0; b < 64; b++) {
            if (!topo.cpu[b].valid || topo.cpu[b].ccx == VENUS_TOPO_NONE) continue;
            compared++;
            if (((shared >> b) & 1) != (topo.cpu[a].ccx == topo.cpu[b].ccx)) {
                fprintf(stderr, "cpu %u and %u: the kernel says shared=%d, the probe's ccx %u/%u\n", a, b, (int)((shared >> b) & 1), topo.cpu[a].ccx, topo.cpu[b].ccx);
                abort();
            }
        }
    }
    printf("venus-place: probed %u CPUs here, %u pairs of them agree with the kernel's L3 sharing (%u CPUs had sysfs)\n", answered, compared, checked_sysfs);
}

int main(void)
{
    test_parse();
    test_pairs_exact();
    test_decide();
    test_topology();
    test_switch();
    test_residency();
    test_apply();
    test_tally();
    test_probe();
    puts("venus-place: parse, pair choice, decisions, topology rule, residency and the tally agree");
    return 0;
}
