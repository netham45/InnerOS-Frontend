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
    /* Game CPUs internal 3..15: the pairs are (14,15) (12,13) (10,11) (8,9) (6,7) (4,5); 3 has no partner */
    assert(venus_place_pairs(0xfff8, 0, 1) == 0xc000);
    assert(venus_place_pairs(0xfff8, 1, 2) == 0x3c00);
    assert(venus_place_pairs(0xfff8, 0, 6) == 0xfff0);
    assert(venus_place_pairs(0xfff8, 6, 6) == 0);
    /* a pair needs both CPUs */
    assert(venus_place_pairs(0xbfff & ~0x7u, 0, 1) == 0x3000);
    /* the system CPUs never make a pair, whatever the set says */
    assert(venus_place_pairs(0xffff, 5, 4) == 0x30 /* (4,5) */ && venus_place_pairs(0x7, 0, 4) == 0);
    assert(venus_place_pairs(0x0003, 0, 1) == 0 && venus_place_pairs(0x000c, 0, 1) == 0 /* (2,3) holds system CPU 2 */);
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
    expl.mask[0] = 0xc000;
    expl.mask[1] = 0x3c00;
    const uint64_t game = 0xfff8;
    expect(&off, VENUS_PLACE_RING, game, PLACE_OFF, 0);
    expect(&off, VENUS_PLACE_WORKER, 0, PLACE_OFF, 0); /* off wins over an unreadable set: nothing is asked, nothing to report */
    expect(&aut, VENUS_PLACE_RING, 0, PLACE_NO_SET, 0);
    /* auto: the ring takes the highest pair, the workers the two below, never 4 or 6 (the class gate), never 0-2 */
    expect(&aut, VENUS_PLACE_RING, game, PLACE_REQUEST, 0xc000);
    expect(&aut, VENUS_PLACE_WORKER, game, PLACE_REQUEST, 0x3c00);
    expect(&aut, VENUS_PLACE_RING, 0xffff, PLACE_REQUEST, 0xc000);
    expect(&aut, VENUS_PLACE_RING, 0x7ff8 & ~0x40u, PLACE_REQUEST, 0x3000);   /* 15 gone: (12,13) */
    expect(&aut, VENUS_PLACE_RING, 0x0007, PLACE_EMPTY, 0);                    /* only the system CPUs */
    expect(&aut, VENUS_PLACE_RING, 0x0050, PLACE_EMPTY, 0);                    /* only the gated ones: no pair left to choose from */
    expect(&aut, VENUS_PLACE_RING, 0x00f0, PLACE_EMPTY, 0);                    /* (4,5) and (6,7) each hold a gated CPU: not offered */
    expect(&aut, VENUS_PLACE_RING, 0x00f0 | 0x0300, PLACE_REQUEST, 0x0300);    /* (8,9) is clean */
    expect(&aut, VENUS_PLACE_WORKER, 0xc000, PLACE_EMPTY, 0);                  /* the ring's pair is the only one: none below it */
    /* explicit: the request is cut to what the thread has, minus the system CPUs */
    expect(&expl, VENUS_PLACE_RING, game, PLACE_REQUEST, 0xc000);
    expect(&expl, VENUS_PLACE_RING, 0xc000, PLACE_SAME, 0xc000);
    expect(&expl, VENUS_PLACE_RING, 0x4000, PLACE_TOO_FEW, 0x4000);            /* one CPU of the two is all it may use */
    expect(&expl, VENUS_PLACE_RING, 0x00ff, PLACE_EMPTY, 0);
    struct venus_place_config sys = {0};
    sys.mask[0] = 0x0007 | 0x0300;
    expect(&sys, VENUS_PLACE_RING, 0xffff, PLACE_REQUEST, 0x0300);
    sys.mask[0] = 0x0007 | 0x0100;
    expect(&sys, VENUS_PLACE_RING, 0xffff, PLACE_TOO_FEW, 0x0100);
    sys.mask[0] = 0x0007;
    expect(&sys, VENUS_PLACE_RING, 0xffff, PLACE_EMPTY, 0);
    /* a request is never wider than the thread's set: this one has CPU 2, a system CPU the request may not keep */
    sys.mask[0] = 0xffff;
    const struct venus_place_decision d = venus_place_decide(&sys, VENUS_PLACE_RING, 0x0ffc);
    assert(d.verdict == PLACE_REQUEST && d.request == 0x0ff8 && (d.request & ~UINT64_C(0x0ffc)) == 0);
    assert(venus_place_decide(&sys, (enum venus_place_role)7, 0xffff).verdict == PLACE_OFF);
}

/* The real call, in a thread of its own so the test's main thread keeps its set. Needs a Linux box with more than 6 CPUs it may use. */
struct apply_arg { int ran; uint64_t before, after_ring, after_refuse, after_auto, after_workers, aux_cpu, sched_cpu; };

static void *apply_thread(void *p)
{
    struct apply_arg *a = p;
    size_t size;
    uint64_t cur;
    if (!venus_place_get(&cur, &size) || popcount(cur & ~UINT64_C(7)) < 6) return NULL;
    a->ran = 1;
    a->before = cur;
    /* the two highest allowed CPUs past the system ones */
    uint64_t usable = cur & ~UINT64_C(7), two = 0;
    for (int i = 63; i >= 0 && popcount(two) < 2; i--)
        if (usable & (UINT64_C(1) << i)) two |= UINT64_C(1) << i;
    struct venus_place_config c = {0};
    c.mask[VENUS_PLACE_RING] = two | 0x7; /* the system CPUs in the request are dropped */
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
    uint64_t usable = a.before & ~UINT64_C(7), two = 0;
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

int main(void)
{
    test_parse();
    test_pairs_exact();
    test_decide();
    test_apply();
    test_tally();
    puts("venus-place: parse, pair choice, decisions and the tally agree");
    return 0;
}
