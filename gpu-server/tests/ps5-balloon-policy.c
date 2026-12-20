/* cc -std=c11 -Wall -Wextra -Werror -o /tmp/ps5-balloon-policy gpu-server/tests/ps5-balloon-policy.c && /tmp/ps5-balloon-policy */
#include "../core/ps5_balloon_policy.h"
#include "../core/ps5_balloon_gpud.h"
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


/* The poll loop's retry behaviour: the core's QUERY fails (no BIND, no balloon device) until the guest has booted; the poll never gives up. */
struct fake {
    int fail_ticks, queries, targets, notes_query, notes_target, query_rc;
    uint64_t now, target, free_bytes, kept_limit;
    bool exact;
};
static int f_query(void *c, uint64_t *t, uint64_t *a)
{
    struct fake *f = c;
    f->queries++;
    *t = *a = f->target;
    return f->fail_ticks-- > 0 ? -6 : 0;
}
static int f_set(void *c, uint64_t want, uint64_t *kept)
{
    struct fake *f = c;
    f->targets++;
    f->target = *kept = want;
    return 0;
}
static uint64_t f_free(void *c, bool *exact) { struct fake *f = c; *exact = f->exact; return f->free_bytes; }
static uint64_t f_zero(void *c) { (void)c; return 0; }
static unsigned f_ctx(void *c) { (void)c; return 1; }
static uint64_t f_now(void *c) { struct fake *f = c; return f->now += 250; }
static void f_note(void *c, const char *what, int rc, uint64_t a, uint64_t b, const struct ps5_balloon_policy_in *in)
{
    struct fake *f = c;
    (void)a; (void)b; (void)in;
    if (what[0] == 'q') { f->notes_query++; f->query_rc = rc; } else f->notes_target++;
}

static void poll_retries(void)
{
    struct fake f = {.fail_ticks = 40, .now = 100000, .free_bytes = 4000 * MIB, .exact = true};
    struct ps5_balloon_io io = {.ctx = &f, .query = f_query, .set_target = f_set, .free_bytes = f_free, .lent_bytes = f_zero,
                                .starved_bytes = f_zero, .contexts = f_ctx, .now_ms = f_now, .note = f_note};
    struct ps5_balloon_policy p = {0};
    int last = 1;

    for (int i = 0; i < 40; i++)
        ps5_balloon_policy_poll(&p, &io, &last);
    assert(f.queries == 40 && f.targets == 0);            /* 40 ticks before the balloon exists: asked every tick, nothing set */
    assert(f.notes_query == 1 && f.query_rc == -6);       /* the failure is reported once, not 40 times */
    ps5_balloon_policy_poll(&p, &io, &last);              /* the guest booted: the next tick works, no restart needed */
    assert(f.targets == 1 && f.target == PG(PS5_BALLOON_RESERVE_BASE * 17 / 16) && f.query_rc == 0 && f.notes_query == 2);
    /* a truncated free-memory walk is still acted on */
    struct fake g = {.now = 100000, .free_bytes = 1500 * MIB, .exact = false};
    io.ctx = &g;
    p = (struct ps5_balloon_policy){0};
    last = 1;
    ps5_balloon_policy_poll(&p, &io, &last);
    assert(g.targets == 1 && g.target == PG(PS5_BALLOON_RESERVE_TIGHT * 17 / 16));
}

/* The GPU is short (an allocation could not get its groups): the TARGETs of the next minute carry the STARVED flag; while the guest has not inflated to the target the same TARGET is sent again every
 * PS5_BALLOON_REASSERT_MS (the core's own starved window is short); after the minute no flag and no repeats. */
struct sfake {
    uint64_t now, target, actual, starve_once;
    unsigned sets, flagged_sets;
    bool flag;
};
static int s_query(void *c, uint64_t *t, uint64_t *a) { struct sfake *f = c; *t = f->target; *a = f->actual; return 0; }
static int s_set(void *c, uint64_t want, uint64_t *kept)
{
    struct sfake *f = c;
    f->sets++;
    f->flagged_sets += f->flag;
    f->target = *kept = want;
    return 0;
}
static uint64_t s_free(void *c, bool *exact) { (void)c; *exact = true; return 4000 * MIB; }
static uint64_t s_starved(void *c) { struct sfake *f = c; const uint64_t v = f->starve_once; f->starve_once = 0; return v; }
static uint64_t s_now(void *c) { struct sfake *f = c; return f->now += 250; }
static void s_mode(void *c, bool starved) { struct sfake *f = c; f->flag = starved; }
static void s_note(void *c, const char *w, int rc, uint64_t a, uint64_t b, const struct ps5_balloon_policy_in *in) { (void)c; (void)w; (void)rc; (void)a; (void)b; (void)in; }

static void poll_starved(void)
{
    struct sfake f = {.now = 100000};
    struct ps5_balloon_io io = {.ctx = &f, .query = s_query, .set_target = s_set, .free_bytes = s_free, .lent_bytes = f_zero, .starved_bytes = s_starved,
                                .contexts = f_ctx, .now_ms = s_now, .note = s_note, .starved = s_mode};
    struct ps5_balloon_policy p = {0};
    int last = 1;

    ps5_balloon_policy_poll(&p, &io, &last);
    assert(f.sets == 1 && f.flagged_sets == 0);                    /* the standing reserve: not a starved target */
    f.actual = f.target;                                           /* the guest inflated it */
    for (int i = 0; i < 20; i++)
        ps5_balloon_policy_poll(&p, &io, &last);
    assert(f.sets == 1);                                           /* steady: nothing sent, nothing repeated */
    f.starve_once = 300 * MIB;                                     /* an allocation found the reserve short */
    ps5_balloon_policy_poll(&p, &io, &last);
    assert(f.sets == 2 && f.flagged_sets == 1);                    /* the boosted target goes out flagged */
    const unsigned sent = f.sets;
    for (int i = 0; i < 19; i++)                                   /* 4.75 s: the guest holds less than the target, but it is too soon to repeat */
        ps5_balloon_policy_poll(&p, &io, &last);
    assert(f.sets == sent);
    ps5_balloon_policy_poll(&p, &io, &last);
    ps5_balloon_policy_poll(&p, &io, &last);
    assert(f.sets == sent + 1 && f.flagged_sets == 2);             /* 5 s: the same target again, flagged */
    f.actual = f.target;                                           /* inflated: no more repeats */
    for (int i = 0; i < 40; i++)
        ps5_balloon_policy_poll(&p, &io, &last);
    assert(f.sets == sent + 1);
    f.actual = 0;                                                  /* the guest gave pages back (its own pressure) after the window */
    for (int i = 0; i < 280; i++)                                  /* past the 60 s window (70 s) */
        ps5_balloon_policy_poll(&p, &io, &last);
    const unsigned flagged = f.flagged_sets;
    for (int i = 0; i < 80; i++)
        ps5_balloon_policy_poll(&p, &io, &last);
    assert(f.flagged_sets == flagged && !f.flag);                  /* the demand lapsed: nothing is flagged any more */
}

/* A streak of clamped raises (the guest was under pressure before the GPU needed anything) backs the next ask off by up to 80 s; a starved demand does not wait for it. */
static void starved_overrides_backoff(void)
{
    struct ps5_balloon_policy p = {0};
    struct ps5_balloon_policy_in in = {.now_ms = 100000, .direct_free_bytes = 100 * MIB, .free_exact = true, .contexts = 1};
    uint64_t want = 0;

    assert(ps5_balloon_policy_step(&p, &in, &want));              /* the standing reserve is asked for */
    in.target_pages = 0;                                            /* the core clamped it (guest pressure) */
    in.now_ms += 250;
    assert(!ps5_balloon_policy_step(&p, &in, &want));              /* the clamp is read: a retry window opens */
    in.now_ms += 2000;
    assert(!ps5_balloon_policy_step(&p, &in, &want));              /* nothing is asked inside it */
    in.starved_bytes = 64 * MIB;                                    /* a buffer could not be served */
    in.now_ms += 250;
    assert(ps5_balloon_policy_step(&p, &in, &want));               /* the demand is asked at once */
    assert(want > PG(PS5_BALLOON_RESERVE_DRY));
    assert(p.clamp_streak == 0 && p.retry_ms == 0);
}

/* gpud's TARGET glue: flagged while starved, retried without the flag on an old core, and the policy thread's nap. */
struct glue_world {
    bool refuse_flag;
    int calls, flagged_calls;
    uint32_t last_flags;
};

static struct glue_world *glue_current;

static int glue_ctl(unsigned op, void *args)
{
    struct ps5_balloon_ctl *c = args;
    struct glue_world *w = glue_current;

    assert(op == PS5_BALLOON_CTL_OP && c->cmd == PS5_BALLOON_TARGET);
    w->calls++;
    w->last_flags = c->flags;
    if (c->flags & PS5_BALLOON_F_STARVED) {
        w->flagged_calls++;
        if (w->refuse_flag)
            return -EINVAL;
    }
    return 0;
}

struct nap_world {
    unsigned slept;
    unsigned pending_after_slices;   /* the counter is nonzero from this many slices on */
};

static bool nap_stopped(void *ctx) { (void)ctx; return false; }
static uint64_t nap_pending(void *ctx) { struct nap_world *n = ctx; return n->slept >= n->pending_after_slices; }
static void nap_sleep(void *ctx, unsigned ms) { struct nap_world *n = ctx; assert(ms == 10); n->slept++; }

static void gpud_glue(void)
{
    struct glue_world w = {0};
    struct ps5_balloon_gpud g = {.ctl = glue_ctl};
    uint64_t kept = 0;
    bool refused = true;

    glue_current = &w;
    assert(ps5_balloon_gpud_set_target(&g, 1000, &kept, &refused) == 0 && !refused && w.calls == 1 && w.last_flags == 0);    /* not starved: no flag */
    ps5_balloon_gpud_starved_mode(&g, true);
    assert(ps5_balloon_gpud_set_target(&g, 1000, &kept, &refused) == 0 && !refused && w.calls == 2 && w.last_flags == PS5_BALLOON_F_STARVED);
    w.refuse_flag = true;                                           /* a core that does not know the flag */
    assert(ps5_balloon_gpud_set_target(&g, 1000, &kept, &refused) == 0 && refused && w.calls == 4 && w.last_flags == 0 && g.flag_refused);
    assert(ps5_balloon_gpud_set_target(&g, 1000, &kept, &refused) == 0 && !refused && w.calls == 5 && w.last_flags == 0);       /* and from then on it is not sent */
    {
        static const int last_rc[] = {0, 1};
        struct nap_world n = {.pending_after_slices = 0};
        struct ps5_balloon_nap nap = {.ctx = &n, .stopped = nap_stopped, .pending = nap_pending, .sleep_ms = nap_sleep};

        ps5_balloon_gpud_nap(&nap, last_rc[0]);
        assert(n.slept == 5);                                        /* a recorded demand ends the nap after 50 ms, not before */
        n = (struct nap_world){.pending_after_slices = 1000};
        ps5_balloon_gpud_nap(&nap, last_rc[0]);
        assert(n.slept == 25);                                       /* no demand: the full 250 ms tick */
        n = (struct nap_world){.pending_after_slices = 0};
        ps5_balloon_gpud_nap(&nap, last_rc[1]);
        assert(n.slept == 25);                                       /* the core does not answer: a pending counter must not spin the poll */
        nap.pending = NULL;
        n = (struct nap_world){0};
        ps5_balloon_gpud_nap(&nap, last_rc[0]);
        assert(n.slept == 25);                                       /* a libvulkan without the symbol: the old tick */
    }
}

int main(void)
{
    poll_retries();
    starved_overrides_backoff();
    gpud_glue();
    poll_starved();
    struct world w = {.in = {.now_ms = 100000, .direct_free_bytes = 4000 * MIB, .free_exact = true}};

    /* No context yet: the standing reserve is held anyway (a game's first buffers come within milliseconds of its context, before a guest can inflate). */
    assert(tick(&w, 250));
    assert(w.in.target_pages == PG(PS5_BALLOON_RESERVE_BASE * 17 / 16));
    assert(!tick(&w, 250));

    /* A Venus context appears with plenty of direct memory: the base reserve is what is already held. */
    w.in.contexts = 1;
    assert(!tick(&w, 250));
    assert(w.in.target_pages == PG(PS5_BALLOON_RESERVE_BASE * 17 / 16));
    assert(!tick(&w, 250));                                 /* steady */

    /* Direct memory runs down: the reserve does NOT follow (the user's ruling: the balloon keeps about 64 MiB it does not lend, not 1 GiB when the pool is dry); a buffer that cannot be
     * served raises it through starvation and the drain forecast below, not through tiers.  The same 64 MiB at every level. */
    assert(PS5_BALLOON_RESERVE_BASE == 64 * MIB && PS5_BALLOON_RESERVE_LOW == PS5_BALLOON_RESERVE_BASE &&
           PS5_BALLOON_RESERVE_TIGHT == PS5_BALLOON_RESERVE_BASE && PS5_BALLOON_RESERVE_DRY == PS5_BALLOON_RESERVE_BASE);
    {
        const uint64_t levels[] = {1500 * MIB, 800 * MIB, 100 * MIB, 3 * MIB};
        for (unsigned i = 0; i < sizeof(levels) / sizeof(levels[0]); i++) {
            w.p.last_ms = 0, w.p.drain_bps = 0;                  /* a step in free memory, not a drain: isolate the reserve */
            w.in.direct_free_bytes = levels[i];
            assert(!tick(&w, 250) && w.in.target_pages == PG(PS5_BALLOON_RESERVE_BASE * 17 / 16));
        }
    }

    /* Buffers borrowed groups: the target is lent + reserve, the reserve is not eaten by the loans. */
    w.in.lent_bytes = 200 * MIB;
    assert(tick(&w, 250) && w.in.target_pages == PG(200 * MIB + PS5_BALLOON_RESERVE_DRY * 17 / 16));

    /* The core's guest-pressure hold refuses a raise: the policy backs off instead of asking every tick. */
    w.hold = true;
    w.in.lent_bytes = 300 * MIB;
    assert(tick(&w, 250));                                  /* asked, the core kept the old target */
    assert(!tick(&w, 250));                                 /* the clamp is seen: no new ask inside the retry window */
    assert(!tick(&w, 5000));
    w.hold = false;
    assert(tick(&w, 6000));                                 /* window over: asks again and is granted */
    assert(w.in.target_pages == PG(300 * MIB + PS5_BALLOON_RESERVE_DRY * 17 / 16));

    /* A guest under repeated pressure: each clamped raise doubles the wait before the next ask (10 s, 20 s, 40 s, then 80 s), a kept raise resets it. */
    {
        struct world s = {.in = {.now_ms = 100000, .direct_free_bytes = 4000 * MIB, .free_exact = true, .contexts = 1}, .hold = true};
        uint64_t asked_at[5];
        int asks = 0;

        s.in.target_pages = 0;
        for (int t = 0; t < 400 && asks < 5; t++) {
            if (tick(&s, 1000)) asked_at[asks++] = s.in.now_ms;     /* the core refuses every raise (hold) */
        }
        assert(asks == 5);
        assert(asked_at[1] - asked_at[0] >= 10000 && asked_at[1] - asked_at[0] < 12000);
        assert(asked_at[2] - asked_at[1] >= 20000 && asked_at[2] - asked_at[1] < 22000);
        assert(asked_at[3] - asked_at[2] >= 40000 && asked_at[3] - asked_at[2] < 42000);
        assert(asked_at[4] - asked_at[3] >= 80000 && asked_at[4] - asked_at[3] < 82000);
        s.hold = false;
        for (int t = 0; t < 200 && s.in.target_pages == 0; t++) tick(&s, 1000);
        assert(s.in.target_pages != 0);
        for (int t = 0; t < 5; t++) tick(&s, 1000);
        assert(s.p.clamp_streak == 0);                            /* kept: the window is back to 10 s */
    }

    /* Starvation raises the reserve even when direct memory looks fine, for a while. */
    {
        struct world s = {.in = {.now_ms = 100000, .direct_free_bytes = 4000 * MIB, .free_exact = true, .contexts = 1}};

        assert(tick(&s, 250) && s.in.target_pages == PG(PS5_BALLOON_RESERVE_BASE * 17 / 16));
        s.in.starved_bytes = 1200 * MIB;
        assert(tick(&s, 250));
        assert(s.in.target_pages == PG(PS5_BALLOON_RESERVE_MAX * 17 / 16));   /* 256 + 2 * 1200 caps at the maximum */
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
        assert(s.in.target_pages == PG(PS5_BALLOON_RESERVE_BASE * 17 / 16));
        assert(steps >= 9);
    }

    /* Lowering never goes below the loans. */
    {
        struct world s = {.in = {.now_ms = 100000, .direct_free_bytes = 4000 * MIB, .free_exact = true, .contexts = 1, .lent_bytes = 400 * MIB}};

        assert(tick(&s, 250));
        for (int i = 0; i < 200; i++)
            tick(&s, 2000);
        assert(s.in.target_pages >= PG(400 * MIB));
        assert(s.in.target_pages == PG(400 * MIB + PS5_BALLOON_RESERVE_BASE * 17 / 16));
        /* the last context goes: the reserve is kept for the idle time, then given back down to the loans */
        s.in.contexts = 0;
        assert(!tick(&s, 10000) && s.in.target_pages == PG(400 * MIB + PS5_BALLOON_RESERVE_BASE * 17 / 16));
        for (int i = 0; i < 100; i++)
            tick(&s, 2000);
        assert(s.in.target_pages == PG(400 * MIB + PS5_BALLOON_RESERVE_BASE * 17 / 16));        /* no context for 30 s: down to the standing floor above the loans, not to nothing */
        s.in.lent_bytes = 0;
        for (int i = 0; i < 100; i++)
            tick(&s, 2000);
        assert(s.in.target_pages == PG(PS5_BALLOON_RESERVE_BASE * 17 / 16));
    }

    /* Tight memory with no context: only the standing floor is raised, not the tight tiers for nobody. */
    {
        struct world s = {.in = {.now_ms = 100000, .direct_free_bytes = 10 * MIB, .free_exact = true}};

        assert(tick(&s, 250) && s.in.target_pages == PG(PS5_BALLOON_RESERVE_BASE * 17 / 16));
        assert(!tick(&s, 250));
    }
    /* The free-memory walk gave up (a fragmented pool) with under FREE_LOW free in the part it counted: the bytes are a lower bound, the pool is tight, and memory is never "calm". */
    {
        struct world s = {.in = {.now_ms = 100000, .direct_free_bytes = 1500 * MIB, .free_exact = false, .contexts = 1}};

        assert(tick(&s, 250) && s.in.target_pages == PG(PS5_BALLOON_RESERVE_TIGHT * 17 / 16));
        for (int i = 0; i < 100; i++)
            assert(!tick(&s, 2000));                        /* no calm, no lowering */
        assert(s.p.calm_since_ms == 0);
        s.in.free_exact = true;
        s.in.direct_free_bytes = 4000 * MIB;
        for (int i = 0; i < 100; i++)
            tick(&s, 2000);
        assert(s.in.target_pages == PG(PS5_BALLOON_RESERVE_BASE * 17 / 16));
    }
    /* A truncated walk whose counted part already holds FREE_LOW or more (the console log: 2716 MiB+ free at the start of a BL4 load, which took 544 MiB of the guest instead of 272): the largest
     * extents are counted first, so that much is really free; the ordinary tiers apply, memory still is never "calm". */
    {
        struct world s = {.in = {.now_ms = 100000, .direct_free_bytes = 2716 * MIB, .free_exact = false, .contexts = 1}};

        assert(tick(&s, 250) && s.in.target_pages == PG(PS5_BALLOON_RESERVE_BASE * 17 / 16));
        for (int i = 0; i < 100; i++)
            assert(!tick(&s, 2000));
        assert(s.p.calm_since_ms == 0);
        s.in.direct_free_bytes = PS5_BALLOON_FREE_LOW - MIB;           /* just under: tight again */
        assert(!tick(&s, 2000) && s.in.target_pages == PG(PS5_BALLOON_RESERVE_BASE * 17 / 16));   /* the reserve is the same 64 MiB under FREE_LOW: nothing changes */
    }
    /* A pool that drains fast gets a reserve for what the next 30 s will take (BL4: ~2 GiB in 90 s), before the tiers say so. */
    {
        struct world s = {.in = {.now_ms = 100000, .direct_free_bytes = 6000 * MIB, .free_exact = true, .contexts = 1}};

        assert(tick(&s, 1000) && s.in.target_pages == PG(PS5_BALLOON_RESERVE_BASE * 17 / 16));
        for (int i = 0; i < 12; i++) {
            s.in.direct_free_bytes -= 23 * MIB;                    /* 23 MiB/s, one tick a second */
            tick(&s, 1000);
        }
        assert(s.p.drain_bps > 15 * MIB && s.p.drain_bps < 30 * MIB);
        assert(s.in.target_pages >= PG(500 * MIB) && s.in.target_pages <= PG(PS5_BALLOON_RESERVE_MAX * 17 / 16));
        assert(s.in.direct_free_bytes > PS5_BALLOON_FREE_LOW);     /* free memory itself still says "plenty" */
        /* a truncated walk gives no rate (lower bounds jitter) */
        s.in.free_exact = false;
        s.in.direct_free_bytes = 1;
        tick(&s, 1000);
        assert(s.p.last_ms == 0);
    }
    puts("PS5 balloon policy passed");
    return 0;
}
