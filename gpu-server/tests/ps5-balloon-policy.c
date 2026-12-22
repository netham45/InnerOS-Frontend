/* cc -std=c11 -Wall -Wextra -Werror -o /tmp/ps5-balloon-policy gpu-server/tests/ps5-balloon-policy.c && /tmp/ps5-balloon-policy */
#include "../core/ps5_balloon_policy.h"
#include "../core/ps5_balloon_gpud.h"
#include <assert.h>
#include <stdio.h>

#define MIB PS5_BALLOON_MIB
#define PG(bytes) ((bytes) / PS5_BALLOON_PAGE_BYTES)
#define RESERVE PG(PS5_BALLOON_RESERVE_BYTES * 17 / 16)

/* The model of the core and the guest: the target the policy sets is what it keeps, unless a pressure hold clamps it; the guest inflates to it at once unless `stalled`. */
struct world {
    struct ps5_balloon_policy p;
    struct ps5_balloon_policy_in in;
    bool hold, stalled;
};

static bool tick(struct world *w, uint64_t advance_ms)
{
    uint64_t want = 0;

    w->in.now_ms += advance_ms;
    const bool set = ps5_balloon_policy_step(&w->p, &w->in, &want);
    w->in.starved_bytes = 0;
    if (set && !(w->hold && want > w->in.target_pages))
        w->in.target_pages = want;
    if (!w->stalled || w->in.actual_pages > w->in.target_pages)
        w->in.actual_pages = w->in.target_pages;
    return set;
}

/* The target is the loans, what is waiting and the 64 MiB reserve: a request is asked once, not again on top of the loan it became. */
static void asks_the_need_and_no_more(void)
{
    struct world w = {.in = {.now_ms = 100000}};

    assert(tick(&w, 250) && w.in.target_pages == RESERVE);
    assert(!tick(&w, 250));
    w.in.waiting_bytes = 625 * MIB;                        /* BL4's and SotTR's 625 MiB buffer */
    w.in.starved_bytes = 625 * MIB;
    assert(tick(&w, 250) && w.in.target_pages == PG(625 * MIB) + RESERVE);
    w.in.waiting_bytes = 0;                                /* served: it is a loan now */
    w.in.lent_bytes = 625 * MIB;
    assert(!tick(&w, 250) && w.in.target_pages == PG(625 * MIB) + RESERVE);
    for (int i = 0; i < 100; i++)
        assert(!tick(&w, 250));
}

/* What a load frees goes back to the guest after it has been surplus for PS5_BALLOON_RETURN_MS, as much as stayed surplus for all of it. */
static void returns_what_stays_surplus(void)
{
    struct world w = {.in = {.now_ms = 100000, .lent_bytes = 1500 * MIB}};

    assert(tick(&w, 250) && w.in.target_pages == PG(1500 * MIB) + RESERVE);
    w.in.lent_bytes = 100 * MIB;                           /* the load is over */
    assert(!tick(&w, 250));
    assert(!tick(&w, 1000));
    w.in.lent_bytes = 300 * MIB;                           /* a small buffer comes and goes inside the window: it is not given away */
    assert(!tick(&w, 1000));
    w.in.lent_bytes = 100 * MIB;
    assert(!tick(&w, 1000));
    assert(tick(&w, PS5_BALLOON_RETURN_MS));
    assert(w.in.target_pages == PG(300 * MIB) + RESERVE);
    for (int i = 0; i < 100; i++)
        tick(&w, 250);
    assert(w.in.target_pages == PG(100 * MIB) + RESERVE);
    w.in.lent_bytes = 0;
    for (int i = 0; i < 100; i++)
        tick(&w, 250);
    assert(w.in.target_pages == RESERVE);                  /* never below the standing reserve */
}

/* A target the guest has not reached and nothing needs any more (the waiter gave up) is lowered at once, not left for the guest to swap toward. */
static void stops_an_unneeded_inflation(void)
{
    struct world w = {.in = {.now_ms = 100000}};

    assert(tick(&w, 250));
    w.stalled = true;
    w.in.waiting_bytes = 500 * MIB;
    assert(tick(&w, 250) && w.in.target_pages == PG(500 * MIB) + RESERVE && w.in.actual_pages == RESERVE);
    w.in.actual_pages = RESERVE + PG(200 * MIB);           /* it got 200 MiB of the way */
    w.in.waiting_bytes = 0;
    assert(tick(&w, 250) && w.in.target_pages == RESERVE + PG(200 * MIB));   /* no more inflating; what is held goes back after the window */
    w.stalled = false;
    for (int i = 0; i < 100; i++)
        tick(&w, 250);
    assert(w.in.target_pages == RESERVE);
}

/* The core clamps a raise (guest pressure): the retry window doubles, up to 8x; a waiting allocation does not wait for it. */
static void backs_off_and_demand_overrides(void)
{
    struct world s = {.in = {.now_ms = 100000}, .hold = true};
    uint64_t asked_at[5];
    int asks = 0;

    for (int t = 0; t < 400 && asks < 5; t++)
        if (tick(&s, 1000))
            asked_at[asks++] = s.in.now_ms;
    assert(asks == 5);
    assert(asked_at[1] - asked_at[0] >= 10000 && asked_at[1] - asked_at[0] < 12000);
    assert(asked_at[2] - asked_at[1] >= 20000 && asked_at[2] - asked_at[1] < 22000);
    assert(asked_at[3] - asked_at[2] >= 40000 && asked_at[3] - asked_at[2] < 42000);
    assert(asked_at[4] - asked_at[3] >= 80000 && asked_at[4] - asked_at[3] < 82000);
    s.hold = false;
    s.in.waiting_bytes = 64 * MIB;
    assert(tick(&s, 250) && s.in.target_pages == PG(64 * MIB) + RESERVE);   /* asked at once */
    assert(s.p.clamp_streak == 0 && s.p.retry_ms == 0);
}

/* The poll loop's retry behaviour: the core's QUERY fails (no BIND, no balloon device) until the guest has booted; the poll never gives up.  While the GPU is starved the raises carry the STARVED
 * flag, the same target is sent again every PS5_BALLOON_REASSERT_MS while the guest has not reached it, and giving back is never flagged. */
struct fake {
    int fail_ticks, queries, sets, flagged_sets, notes_query, query_rc;
    uint64_t now, target, actual, waiting, starve_once, lent;
    bool flag;
};
static int f_query(void *c, uint64_t *t, uint64_t *a)
{
    struct fake *f = c;
    f->queries++;
    *t = f->target;
    *a = f->actual;
    return f->fail_ticks-- > 0 ? -6 : 0;
}
static int f_set(void *c, uint64_t want, uint64_t *kept)
{
    struct fake *f = c;
    f->sets++;
    f->flagged_sets += f->flag;
    f->target = *kept = want;
    return 0;
}
static uint64_t f_lent(void *c) { return ((struct fake *)c)->lent; }
static uint64_t f_waiting(void *c) { return ((struct fake *)c)->waiting; }
static uint64_t f_starved(void *c) { struct fake *f = c; const uint64_t v = f->starve_once; f->starve_once = 0; return v; }
static uint64_t f_now(void *c) { struct fake *f = c; return f->now += 250; }
static void f_mode(void *c, bool starved) { ((struct fake *)c)->flag = starved; }
static void f_note(void *c, const char *what, int rc, uint64_t a, uint64_t b, const struct ps5_balloon_policy_in *in)
{
    struct fake *f = c;
    (void)a; (void)b; (void)in;
    if (what[0] == 'q') { f->notes_query++; f->query_rc = rc; }
}

static void poll_loop(void)
{
    struct fake f = {.fail_ticks = 40, .now = 100000};
    const struct ps5_balloon_io io = {.ctx = &f, .query = f_query, .set_target = f_set, .lent_bytes = f_lent, .waiting_bytes = f_waiting,
                                      .starved_bytes = f_starved, .now_ms = f_now, .note = f_note, .starved = f_mode};
    struct ps5_balloon_policy p = {0};
    int last = 1;

    for (int i = 0; i < 40; i++)
        ps5_balloon_policy_poll(&p, &io, &last);
    assert(f.queries == 40 && f.sets == 0);                /* 40 ticks before the balloon exists: asked every tick, nothing set */
    assert(f.notes_query == 1 && f.query_rc == -6);        /* the failure is reported once, not 40 times */
    ps5_balloon_policy_poll(&p, &io, &last);               /* the guest booted: the next tick works, no restart needed */
    assert(f.sets == 1 && f.flagged_sets == 0 && f.target == RESERVE && f.notes_query == 2);
    f.actual = f.target;
    f.starve_once = f.waiting = 300 * MIB;                 /* an allocation is waiting */
    ps5_balloon_policy_poll(&p, &io, &last);
    assert(f.sets == 2 && f.flagged_sets == 1 && f.target == PG(300 * MIB) + RESERVE);
    for (int i = 0; i < 19; i++)                           /* 4.75 s: not reached yet, too soon to repeat */
        ps5_balloon_policy_poll(&p, &io, &last);
    assert(f.sets == 2);
    ps5_balloon_policy_poll(&p, &io, &last);
    ps5_balloon_policy_poll(&p, &io, &last);
    assert(f.sets == 3 && f.flagged_sets == 2);            /* 5 s: the same target again, flagged */
    f.actual = f.target;
    f.waiting = 0;
    f.lent = 300 * MIB;
    for (int i = 0; i < 280; i++)                          /* 70 s: past the starved window */
        ps5_balloon_policy_poll(&p, &io, &last);
    assert(f.sets == 3);
    f.lent = 0;                                            /* freed: given back, not flagged */
    for (int i = 0; i < 40; i++)
        ps5_balloon_policy_poll(&p, &io, &last);
    assert(f.sets == 4 && f.flagged_sets == 2 && f.target == RESERVE);
    f.starve_once = 1;                                     /* starved again, but what goes out now lowers: no flag */
    f.actual = f.target = PG(900 * MIB);
    for (int i = 0; i < 40; i++)
        ps5_balloon_policy_poll(&p, &io, &last);
    assert(f.flagged_sets == 2);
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
    asks_the_need_and_no_more();
    returns_what_stays_surplus();
    stops_an_unneeded_inflation();
    backs_off_and_demand_overrides();
    poll_loop();
    gpud_glue();
    puts("PS5 balloon policy passed");
    return 0;
}
