/* cc -std=c11 -Wall -Wextra -Werror -o /tmp/ps5-balloon-policy gpu-server/tests/ps5-balloon-policy.c && /tmp/ps5-balloon-policy */
#include "../core/ps5_balloon_policy.h"
#include <assert.h>
#include <stdio.h>

#define MIB PS5_BALLOON_MIB
#define PG(bytes) ((bytes) / PS5_BALLOON_PAGE_BYTES)

/* The model of the core: the target the policy sets is what it keeps, unless a pressure hold clamps it. */
struct world {
    struct ps5_balloon_policy p;
    struct ps5_balloon_policy_in in;
    bool hold;
};

static bool tick(struct world *w, uint64_t advance_ms)
{
    uint64_t want = 0;

    w->in.now_ms += advance_ms;
    if (!ps5_balloon_policy_step(&w->p, &w->in, &want)) {
        w->in.starved_bytes = 0;
        return false;
    }
    w->in.starved_bytes = 0;
    if (!(w->hold && want > w->in.target_pages))
        w->in.target_pages = want, w->in.actual_pages = want;
    return true;
}

int main(void)
{
    struct world w = {.in = {.now_ms = 100000, .direct_free_bytes = 4000 * MIB, .free_exact = true}};

    /* No context, nothing held: the balloon stays out of the way. */
    assert(!tick(&w, 250));
    assert(w.in.target_pages == 0);

    /* A Venus context appears with plenty of direct memory: the base reserve, with the dust margin. */
    w.in.contexts = 1;
    assert(tick(&w, 250));
    assert(w.in.target_pages == PG(128 * MIB * 17 / 16));
    assert(!tick(&w, 250));                                 /* steady */

    /* Direct memory runs down: the reserve follows, immediately, in tiers. */
    w.in.direct_free_bytes = 1500 * MIB;
    assert(tick(&w, 250) && w.in.target_pages == PG(256 * MIB * 17 / 16));
    w.in.direct_free_bytes = 800 * MIB;
    assert(tick(&w, 250) && w.in.target_pages == PG(512 * MIB * 17 / 16));
    w.in.direct_free_bytes = 100 * MIB;
    assert(tick(&w, 250) && w.in.target_pages == PG(768 * MIB * 17 / 16));

    /* Buffers borrowed groups: the target is lent + reserve, the reserve is not eaten by the loans. */
    w.in.lent_bytes = 200 * MIB;
    assert(tick(&w, 250) && w.in.target_pages == PG(200 * MIB + 768 * MIB * 17 / 16));

    /* The core's guest-pressure hold refuses a raise: the policy backs off instead of asking every tick. */
    w.hold = true;
    w.in.lent_bytes = 300 * MIB;
    assert(tick(&w, 250));                                  /* asked, the core kept the old target */
    assert(!tick(&w, 250));                                 /* the clamp is seen: no new ask inside the retry window */
    assert(!tick(&w, 5000));
    w.hold = false;
    assert(tick(&w, 6000));                                 /* window over: asks again and is granted */
    assert(w.in.target_pages == PG(300 * MIB + 768 * MIB * 17 / 16));

    /* Starvation raises the reserve even when direct memory looks fine, for a while. */
    {
        struct world s = {.in = {.now_ms = 100000, .direct_free_bytes = 4000 * MIB, .free_exact = true, .contexts = 1}};

        assert(tick(&s, 250) && s.in.target_pages == PG(128 * MIB * 17 / 16));
        s.in.starved_bytes = 400 * MIB;
        assert(tick(&s, 250));
        assert(s.in.target_pages == PG(PS5_BALLOON_RESERVE_MAX * 17 / 16));   /* 128 + 2 * 400 caps at the maximum */
        assert(!tick(&s, 30000));                           /* still boosted, nothing to change */
        assert(!tick(&s, 20000));                           /* ... but lowering waits for calm memory AND the boost to end */
        assert(s.p.boost_until_ms > s.in.now_ms);
        /* the boost ends and memory has been calm: the reserve steps down 64 MiB at a time to the base */
        uint64_t last = s.in.target_pages;
        int steps = 0;

        for (int i = 0; i < 100; i++) {
            if (tick(&s, 2000)) {
                assert(s.in.target_pages < last && last - s.in.target_pages <= PG(PS5_BALLOON_LOWER_STEP));
                last = s.in.target_pages;
                steps++;
            }
        }
        assert(s.in.target_pages == PG(128 * MIB * 17 / 16));
        assert(steps >= 9);
    }

    /* Lowering never goes below the loans. */
    {
        struct world s = {.in = {.now_ms = 100000, .direct_free_bytes = 4000 * MIB, .free_exact = true, .contexts = 1, .lent_bytes = 400 * MIB}};

        assert(tick(&s, 250));
        for (int i = 0; i < 200; i++)
            tick(&s, 2000);
        assert(s.in.target_pages >= PG(400 * MIB));
        assert(s.in.target_pages == PG(400 * MIB + 128 * MIB * 17 / 16));
        /* the last context goes: the reserve is kept for the idle time, then given back down to the loans */
        s.in.contexts = 0;
        assert(!tick(&s, 10000) && s.in.target_pages == PG(400 * MIB + 128 * MIB * 17 / 16));
        for (int i = 0; i < 100; i++)
            tick(&s, 2000);
        assert(s.in.target_pages == PG(400 * MIB));
        s.in.lent_bytes = 0;
        for (int i = 0; i < 100; i++)
            tick(&s, 2000);
        assert(s.in.target_pages == 0);
    }

    /* Tight memory with no context: nothing is raised for nobody. */
    {
        struct world s = {.in = {.now_ms = 100000, .direct_free_bytes = 10 * MIB, .free_exact = true}};

        assert(!tick(&s, 250) && s.in.target_pages == 0);
    }
    /* The free-memory walk gave up (a fragmented pool): the bytes are a lower bound, the pool is tight, and memory is never "calm". */
    {
        struct world s = {.in = {.now_ms = 100000, .direct_free_bytes = 4000 * MIB, .free_exact = false, .contexts = 1}};

        assert(tick(&s, 250) && s.in.target_pages == PG(512 * MIB * 17 / 16));
        for (int i = 0; i < 100; i++)
            assert(!tick(&s, 2000));                        /* no calm, no lowering */
        assert(s.p.calm_since_ms == 0);
        s.in.free_exact = true;
        for (int i = 0; i < 100; i++)
            tick(&s, 2000);
        assert(s.in.target_pages == PG(128 * MIB * 17 / 16));
    }
    puts("PS5 balloon policy passed");
    return 0;
}
