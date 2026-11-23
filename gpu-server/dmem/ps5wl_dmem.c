/* gpud direct-memory arena over the guest balloon. See ps5wl_dmem.h for the contract and
 * ~/lkl-kernel/docs/PS5_GPU_BALLOON.md for the window state machine on the other side.
 *
 * Structure:
 *   - a preallocated window table (one record per 2 MiB of guest RAM) with a 128-bit allocation bitmap
 *     per window (16 KiB granules, so the "free interval list" is the zero runs of the bitmap and a free
 *     coalesces by construction), a lend-order list of every window and an "avail" list (LENT, not
 *     revoked, some granule free) in lend order, which the allocator walks oldest first;
 *   - window state NONE -> LENT -> PUTTING -> NONE. PUTTING is entered under the lock BEFORE the lock is
 *     dropped for the backend call and a PUTTING window is invisible to the allocator;
 *   - one mutex; the arena thread is the only caller of the backend and drops the mutex around each call.
 */
#define _POSIX_C_SOURCE 200809L
#include "ps5wl_dmem.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define WIN   PS5WL_DMEM_WINDOW
#define GRAN  PS5WL_DMEM_GRANULE
#define GPW   128u                      /* granules per window */
#define NIL   UINT32_MAX
#define MS_NS UINT64_C(1000000)
#define MAX_RAISES 4                    /* demand re-raises after a successful get that still left no fit */

enum { W_NONE = 0, W_LENT, W_PUTTING };
enum { M_PROBING = 0, M_BALLOON, M_FALLBACK, M_DEAD };
enum { GET_NONE = 0, GET_OK, GET_SOFT, GET_HARD };

struct win {
    uint64_t bm[2];                     /* bit set = granule allocated */
    uint64_t seq;                       /* lend sequence (ascending = older) */
    uint64_t idle_since;                /* ns, valid while used == 0 */
    uint32_t all_prev, all_next;        /* lend-order list of LENT/PUTTING windows */
    uint32_t av_prev, av_next;          /* avail list, lend order */
    uint16_t used;                      /* allocated granules */
    uint16_t ext;
    uint8_t state, revoked, in_avail;
};

struct xext { uint64_t phys, len, goff; };

static struct {
    int inited;
    int mode;
    int stop, probed, cb_pending;
    pthread_mutex_t m;
    pthread_cond_t arena_cv, alloc_cv, probe_cv;
    pthread_t thr;
    int have_thr;
    struct ps5wl_dmem_backend be;
    struct ps5wl_dmem_config cfg;
    uint64_t trim_ns, low, high, keep_windows;
    struct xext *ext;
    unsigned next;
    struct win *win;
    uint32_t nwin;
    uint32_t *sel;                      /* arena-thread scratch: windows selected for PUT */
    struct ps5wl_dmem_win_run *runs;    /* arena-thread scratch: PUT runs */
    int *run_rc;
    uint32_t all_head, all_tail, av_head, av_tail;
    uint64_t lend_seq;
    unsigned wholly_free;               /* LENT windows with used == 0 */
    int epoch_valid;
    uint64_t epoch;
    /* demand / refill */
    unsigned nwaiters;
    uint64_t demand_total, oneshot;
    int demand_kick, wm_kick_sent;
    uint64_t get_gen;
    int last_get;
    uint64_t get_retry_at, wm_retry_at, wm_holdoff_until, put_retry_at, last_query;
    uint64_t reclaim_pending;           /* bytes the core still wants back (last QUERY) */
    int reclaim_short_counted;
} G;

static struct ps5wl_dmem_stats S;       /* survives fini (last values); written under G.m */

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static void abs_ts(uint64_t ns, struct timespec *ts)
{
    ts->tv_sec = (time_t)(ns / 1000000000u);
    ts->tv_nsec = (long)(ns % 1000000000u);
}

static uint64_t round_win(uint64_t v) { return (v + WIN - 1) & ~(WIN - 1); }

/* ---- 128-bit granule bitmap -------------------------------------------------------------------- */

static unsigned bm_next(const uint64_t bm[2], unsigned from, int want_one)
{
    while (from < GPW) {
        unsigned wd = from >> 6, sh = from & 63;
        uint64_t v = want_one ? bm[wd] : ~bm[wd];
        v >>= sh;
        if (v)
            return from + (unsigned)__builtin_ctzll(v);
        from = (wd + 1) << 6;
    }
    return GPW;
}

static uint64_t word_mask(unsigned s, unsigned n)       /* n bits from bit s of one word, s + n <= 64 */
{
    return (n == 64 ? ~UINT64_C(0) : ((UINT64_C(1) << n) - 1)) << s;
}

static void bm_range(unsigned s, unsigned n, uint64_t m[2])
{
    m[0] = m[1] = 0;
    if (s < 64) {
        unsigned c = n < 64 - s ? n : 64 - s;
        m[0] = word_mask(s, c);
        if (n > c)
            m[1] = word_mask(0, n - c);
    } else {
        m[1] = word_mask(s - 64, n);
    }
}

static void bm_set(uint64_t bm[2], unsigned s, unsigned n)
{
    uint64_t m[2];
    bm_range(s, n, m);
    bm[0] |= m[0];
    bm[1] |= m[1];
}

static unsigned bm_clear(uint64_t bm[2], unsigned s, unsigned n)   /* returns granules actually cleared */
{
    uint64_t m[2];
    unsigned c;
    bm_range(s, n, m);
    c = (unsigned)__builtin_popcountll(bm[0] & m[0]) + (unsigned)__builtin_popcountll(bm[1] & m[1]);
    bm[0] &= ~m[0];
    bm[1] &= ~m[1];
    return c;
}

static int bm_all_set(const uint64_t bm[2], unsigned s, unsigned n)
{
    uint64_t m[2];
    bm_range(s, n, m);
    return (bm[0] & m[0]) == m[0] && (bm[1] & m[1]) == m[1];
}

/* ---- lists ------------------------------------------------------------------------------------- */

static void all_append(uint32_t i)
{
    struct win *w = &G.win[i];
    w->all_next = NIL;
    w->all_prev = G.all_tail;
    if (G.all_tail != NIL)
        G.win[G.all_tail].all_next = i;
    else
        G.all_head = i;
    G.all_tail = i;
}

static void all_remove(uint32_t i)
{
    struct win *w = &G.win[i];
    if (w->all_prev != NIL) G.win[w->all_prev].all_next = w->all_next; else G.all_head = w->all_next;
    if (w->all_next != NIL) G.win[w->all_next].all_prev = w->all_prev; else G.all_tail = w->all_prev;
}

static void av_remove(uint32_t i)
{
    struct win *w = &G.win[i];
    if (!w->in_avail)
        return;
    if (w->av_prev != NIL) G.win[w->av_prev].av_next = w->av_next; else G.av_head = w->av_next;
    if (w->av_next != NIL) G.win[w->av_next].av_prev = w->av_prev; else G.av_tail = w->av_prev;
    w->in_avail = 0;
}

static void av_insert(uint32_t i)                       /* keeps the list sorted by seq */
{
    struct win *w = &G.win[i];
    uint32_t p = G.av_tail;
    if (w->in_avail)
        return;
    while (p != NIL && G.win[p].seq > w->seq)
        p = G.win[p].av_prev;
    w->av_prev = p;
    w->av_next = p == NIL ? G.av_head : G.win[p].av_next;
    if (p == NIL) G.av_head = i; else G.win[p].av_next = i;
    if (w->av_next != NIL) G.win[w->av_next].av_prev = i; else G.av_tail = i;
    w->in_avail = 1;
}

/* ---- epoch / halt ------------------------------------------------------------------------------ */

static int epoch_changed(uint64_t e)
{
    return G.epoch_valid && e != G.epoch;
}

static void adopt_epoch(uint64_t e)                     /* lock held; arena thread */
{
    if (!G.epoch_valid) {
        G.epoch_valid = 1;
        G.epoch = e;
    }
    S.epoch = G.epoch;
}

/* Epoch changed: the core dropped its table. Drop ours WITHOUT a PUT. Lock held, arena thread only. */
static void halt(void)
{
    uint64_t lent = S.lent_bytes;
    memset(G.win, 0, (size_t)G.nwin * sizeof(*G.win));
    G.all_head = G.all_tail = G.av_head = G.av_tail = NIL;
    G.wholly_free = 0;
    S.dropped_bytes += lent;
    S.lent_bytes = S.used_bytes = S.idle_bytes = S.putting_bytes = 0;
    S.windows_lent = S.windows_putting = 0;
    G.mode = M_DEAD;
    S.dead = 1;
    G.demand_kick = 0;
    G.cb_pending = G.cfg.on_epoch != NULL;
    pthread_cond_broadcast(&G.alloc_cv);
}

/* ---- accounting of allocations ----------------------------------------------------------------- */

static uint64_t key_of(uint64_t gs, uint64_t n)         /* oldest lend sequence among the windows touched */
{
    uint64_t k = UINT64_MAX;
    uint64_t wi;
    for (wi = gs / GPW; wi <= (gs + n - 1) / GPW; wi++)
        if (G.win[wi].seq < k)
            k = G.win[wi].seq;
    return k;
}

static void mark_used(uint64_t gs, uint64_t n)
{
    while (n) {
        uint32_t wi = (uint32_t)(gs / GPW);
        unsigned s = (unsigned)(gs % GPW);
        unsigned c = n < GPW - s ? (unsigned)n : GPW - s;
        struct win *w = &G.win[wi];
        if (w->used == 0)
            G.wholly_free--;
        bm_set(w->bm, s, c);
        w->used = (uint16_t)(w->used + c);
        if (w->used == GPW)
            av_remove(wi);
        S.used_bytes += (uint64_t)c * GRAN;
        S.idle_bytes -= (uint64_t)c * GRAN;
        gs += c;
        n -= c;
    }
}

/* returns 1 when a window became wholly free and something wants it promptly */
static int mark_free(uint64_t gs, uint64_t n, uint64_t now)
{
    int wake = 0;
    while (n) {
        uint32_t wi = (uint32_t)(gs / GPW);
        unsigned s = (unsigned)(gs % GPW);
        unsigned c = n < GPW - s ? (unsigned)n : GPW - s;
        struct win *w = &G.win[wi];
        unsigned cleared = bm_clear(w->bm, s, c);
        int was_full = w->used == GPW;
        w->used = (uint16_t)(w->used - cleared);
        S.used_bytes -= (uint64_t)cleared * GRAN;
        S.idle_bytes += (uint64_t)cleared * GRAN;
        if (w->used == 0 && cleared) {
            G.wholly_free++;
            w->idle_since = now;
            if (w->revoked || G.reclaim_pending)
                wake = 1;
        }
        if (was_full && cleared && w->state == W_LENT && !w->revoked)
            av_insert(wi);
        gs += c;
        n -= c;
    }
    return wake;
}

static struct ps5wl_dmem_run gran_run(uint64_t gs, uint64_t n)
{
    uint64_t goff = gs * GRAN;
    const struct xext *e = &G.ext[G.win[gs / GPW].ext];
    struct ps5wl_dmem_run r;
    r.dmem = e->phys + (goff - e->goff);
    r.len = n * GRAN;
    return r;
}

/* ---- placement --------------------------------------------------------------------------------- */

typedef void (*iv_fn)(void *ctx, uint64_t cs, uint64_t ce);

/* Maximal free intervals over LENT, non-revoked windows in guest-offset order. An interval never crosses a
 * donation extent (its dmem would not be contiguous). */
static void scan_intervals(iv_fn fn, void *ctx)
{
    uint64_t cs = 0, ce = 0;
    int valid = 0;
    uint16_t cext = 0;
    uint32_t i;
    for (i = 0; i < G.nwin; i++) {
        const struct win *w = &G.win[i];
        uint64_t base = (uint64_t)i * GPW;
        unsigned s, e;
        if (w->state != W_LENT || w->revoked || w->used == GPW)
            continue;
        for (s = bm_next(w->bm, 0, 0); s < GPW; s = bm_next(w->bm, e, 0)) {
            e = bm_next(w->bm, s, 1);
            if (valid && base + s == ce && w->ext == cext) {
                ce = base + e;
            } else {
                if (valid)
                    fn(ctx, cs, ce);
                cs = base + s;
                ce = base + e;
                cext = w->ext;
                valid = 1;
            }
        }
    }
    if (valid)
        fn(ctx, cs, ce);
}

struct span_ctx {
    uint64_t n, a;
    int found;
    uint64_t start, key, len;
};

static void span_cand(struct span_ctx *c, uint64_t p, uint64_t ilen)
{
    uint64_t k = key_of(p, c->n);
    if (!c->found || k < c->key || (k == c->key && ilen < c->len)) {
        c->found = 1;
        c->start = p;
        c->key = k;
        c->len = ilen;
    }
}

static void span_cb(void *ctx, uint64_t cs, uint64_t ce)
{
    struct span_ctx *c = ctx;
    uint64_t ilen = ce - cs;
    uint64_t p1, p2;
    if (ilen < c->n)
        return;
    p1 = (cs + c->a - 1) & ~(c->a - 1);
    if (p1 + c->n <= ce)
        span_cand(c, p1, ilen);
    p2 = (ce - c->n) & ~(c->a - 1);
    if (p2 >= cs && p2 != p1)
        span_cand(c, p2, ilen);
}

struct big_ctx {
    uint64_t a;
    int found;
    uint64_t start, usable, key;
};

static void big_cb(void *ctx, uint64_t cs, uint64_t ce)
{
    struct big_ctx *c = ctx;
    uint64_t p = (cs + c->a - 1) & ~(c->a - 1);
    uint64_t u, k;
    if (p >= ce)
        return;
    u = ce - p;
    k = key_of(p, 1);
    if (!c->found || u > c->usable || (u == c->usable && k < c->key)) {
        c->found = 1;
        c->start = p;
        c->usable = u;
        c->key = k;
    }
}

/* Lock held. Returns 0 and fills runs, or -ENOMEM. */
static int place(uint64_t bytes, uint64_t align, unsigned flags, struct ps5wl_dmem_run *runs,
                 unsigned max_runs, unsigned *nruns)
{
    uint64_t n = bytes / GRAN, a = align / GRAN;
    uint32_t i;

    if (S.idle_bytes < bytes)
        return -ENOMEM;

    /* 1. one run inside one window: oldest window that has a fit, best-fit interval in it */
    if (n <= GPW) {
        for (i = G.av_head; i != NIL; i = G.win[i].av_next) {
            const struct win *w = &G.win[i];
            unsigned s, e, best_s = GPW, best_l = GPW + 1;
            if (GPW - w->used < n)
                continue;
            for (s = bm_next(w->bm, 0, 0); s < GPW; s = bm_next(w->bm, e, 0)) {
                unsigned p;
                e = bm_next(w->bm, s, 1);
                p = (unsigned)((s + a - 1) & ~(a - 1));
                if (p + n <= e && e - s < best_l) {
                    best_s = p;
                    best_l = e - s;
                }
            }
            if (best_s != GPW) {
                uint64_t gs = (uint64_t)i * GPW + best_s;
                mark_used(gs, n);
                runs[0] = gran_run(gs, n);
                *nruns = 1;
                return 0;
            }
        }
    }

    /* 2. one run across windows (inside one extent) */
    {
        struct span_ctx c = { .n = n, .a = a };
        scan_intervals(span_cb, &c);
        if (c.found) {
            mark_used(c.start, n);
            runs[0] = gran_run(c.start, n);
            *nruns = 1;
            return 0;
        }
    }

    /* 3. several runs, largest free intervals first */
    if ((flags & PS5WL_DMEM_ALLOW_SPLIT) && max_runs > 1) {
        uint64_t gs[PS5WL_DMEM_MAX_RUNS], gl[PS5WL_DMEM_MAX_RUNS];
        uint64_t rem = n;
        unsigned k = 0, r;
        if (max_runs > PS5WL_DMEM_MAX_RUNS)
            max_runs = PS5WL_DMEM_MAX_RUNS;
        while (rem && k < max_runs) {
            struct big_ctx c = { .a = a };
            uint64_t t;
            scan_intervals(big_cb, &c);
            if (!c.found)
                break;
            t = c.usable < rem ? c.usable : rem;
            mark_used(c.start, t);
            gs[k] = c.start;
            gl[k] = t;
            k++;
            rem -= t;
        }
        if (rem) {
            uint64_t now = now_ns();
            for (r = 0; r < k; r++)
                mark_free(gs[r], gl[r], now);
            return -ENOMEM;
        }
        for (r = 0; r < k; r++)
            runs[r] = gran_run(gs[r], gl[r]);
        *nruns = k;
        S.split_allocs += k > 1;
        return 0;
    }
    return -ENOMEM;
}

/* ---- alloc / free ------------------------------------------------------------------------------ */

static int is_pow2(uint64_t v) { return v && !(v & (v - 1)); }

int ps5wl_dmem_alloc(uint64_t bytes, uint64_t align, unsigned flags, unsigned timeout_ms,
                     struct ps5wl_dmem_run *runs, unsigned max_runs, unsigned *nruns)
{
    int rc;
    int registered = 0;
    unsigned raises = 0;
    uint64_t gen = 0, deadline = 0;

    if (!runs || !nruns || !max_runs || !bytes || bytes % GRAN || !is_pow2(align) || align < GRAN ||
        align > WIN)
        return -EINVAL;
    *nruns = 0;
    if (!G.inited)
        return -ENODEV;
    if (!(flags & PS5WL_DMEM_ALLOW_SPLIT))
        max_runs = 1;

    pthread_mutex_lock(&G.m);
    S.alloc_calls++;
    if (G.mode == M_BALLOON && bytes > (uint64_t)G.nwin * WIN) {
        S.alloc_failures++;
        pthread_mutex_unlock(&G.m);
        return -ENOMEM;
    }
    for (;;) {
        if (G.stop || G.mode == M_DEAD) {
            rc = -ENODEV;
            break;
        }
        if (G.mode == M_FALLBACK) {
            rc = 1;
            break;
        }
        rc = place(bytes, align, flags, runs, max_runs, nruns);
        if (rc == 0) {
            if (!G.wm_kick_sent && S.idle_bytes < G.low && S.windows_lent + S.windows_putting) {
                G.wm_kick_sent = 1;
                pthread_cond_signal(&G.arena_cv);
            }
            break;
        }
        if (!registered) {
            S.alloc_waits++;
            if (!timeout_ms) {                           /* kick the refill, do not wait */
                if (bytes > G.oneshot)
                    G.oneshot = bytes;
                pthread_cond_signal(&G.arena_cv);
                break;
            }
            deadline = now_ns() + (uint64_t)timeout_ms * MS_NS;
            registered = 1;
            G.nwaiters++;
            G.demand_total += bytes;
            G.demand_kick = 1;
            gen = G.get_gen;
            pthread_cond_signal(&G.arena_cv);
        } else {
            if (G.get_gen != gen) {
                gen = G.get_gen;
                if (G.last_get == GET_HARD)
                    break;
                if (G.last_get == GET_OK && raises < MAX_RAISES) {
                    raises++;
                    G.demand_kick = 1;
                    pthread_cond_signal(&G.arena_cv);
                }
            }
            if (now_ns() >= deadline)
                break;
        }
        {
            struct timespec ts;
            abs_ts(deadline, &ts);
            pthread_cond_timedwait(&G.alloc_cv, &G.m, &ts);
        }
    }
    if (registered) {
        G.demand_total -= bytes;
        if (--G.nwaiters == 0)
            G.demand_kick = 0;
    }
    if (rc > 0) {                                        /* SDK fallback: today's single-run path */
        pthread_mutex_unlock(&G.m);
        if (!G.be.sdk_alloc)
            return -ENODEV;
        {
            uint64_t dmem = 0;
            rc = G.be.sdk_alloc(G.be.cookie, bytes, align, &dmem);
            if (rc == 0) {
                runs[0].dmem = dmem;
                runs[0].len = bytes;
                *nruns = 1;
                pthread_mutex_lock(&G.m);
                S.fallback_sdk_bytes += bytes;
                pthread_mutex_unlock(&G.m);
            } else {
                pthread_mutex_lock(&G.m);
                S.alloc_failures++;
                pthread_mutex_unlock(&G.m);
            }
        }
        return rc;
    }
    if (rc)
        S.alloc_failures++;
    pthread_mutex_unlock(&G.m);
    return rc;
}

/* dmem range -> first granule + count; -EINVAL when it is not granule aligned or leaves one extent */
static int dmem_to_gran(uint64_t dmem, uint64_t len, uint64_t *gs, uint64_t *n)
{
    unsigned j;
    if (!len || len % GRAN)
        return -EINVAL;
    for (j = 0; j < G.next; j++) {
        const struct xext *e = &G.ext[j];
        if (dmem >= e->phys && dmem - e->phys < e->len) {
            uint64_t goff;
            if (len > e->len - (dmem - e->phys) || (dmem - e->phys) % GRAN)
                return -EINVAL;
            goff = e->goff + (dmem - e->phys);
            *gs = goff / GRAN;
            *n = len / GRAN;
            return 0;
        }
    }
    return -EINVAL;
}

int ps5wl_dmem_free(const struct ps5wl_dmem_run *runs, unsigned nruns)
{
    unsigned r;
    int rc = 0;
    int wake = 0;
    uint64_t now;

    if (!runs && nruns)
        return -EINVAL;
    if (!G.inited)
        return -ENODEV;
    pthread_mutex_lock(&G.m);
    S.free_calls++;
    if (G.mode == M_FALLBACK) {
        pthread_mutex_unlock(&G.m);
        for (r = 0; r < nruns; r++) {
            int e = G.be.sdk_free ? G.be.sdk_free(G.be.cookie, runs[r].dmem, runs[r].len) : -ENODEV;
            if (e && !rc)
                rc = e;
        }
        return rc;
    }
    if (G.mode == M_DEAD) {
        pthread_mutex_unlock(&G.m);
        return -ENODEV;
    }
    /* verify everything first: all or nothing */
    for (r = 0; r < nruns && rc == 0; r++) {
        uint64_t gs = 0, n = 0, g;
        rc = dmem_to_gran(runs[r].dmem, runs[r].len, &gs, &n);
        for (g = gs; rc == 0 && g < gs + n;) {
            uint32_t wi = (uint32_t)(g / GPW);
            unsigned s = (unsigned)(g % GPW);
            unsigned c = gs + n - g < GPW - s ? (unsigned)(gs + n - g) : GPW - s;
            const struct win *w = &G.win[wi];
            if (wi >= G.nwin || w->state != W_LENT || !bm_all_set(w->bm, s, c))
                rc = -EINVAL;
            g += c;
        }
    }
    if (rc) {
        S.bad_frees++;
        pthread_mutex_unlock(&G.m);
        return rc;
    }
    now = now_ns();
    for (r = 0; r < nruns; r++) {
        uint64_t gs, n;
        dmem_to_gran(runs[r].dmem, runs[r].len, &gs, &n);
        wake |= mark_free(gs, n, now);
    }
    if (wake)
        pthread_cond_signal(&G.arena_cv);
    if (G.nwaiters)
        pthread_cond_broadcast(&G.alloc_cv);
    pthread_mutex_unlock(&G.m);
    return 0;
}

/* ---- backend calls (arena thread; lock held on entry and exit, dropped around the call) ----------- */

/* Window state PUTTING -> NONE, lock held. */
static void win_gone(uint32_t i)
{
    struct win *w = &G.win[i];
    all_remove(i);
    S.lent_bytes -= WIN;
    S.putting_bytes -= WIN;
    S.windows_putting--;
    {
        uint16_t ext = w->ext;                       /* the window -> extent map is fixed at init: a returned window keeps it */
        memset(w, 0, sizeof(*w));
        w->ext = ext;
    }
}

/* PUTTING -> LENT again after a failed put, lock held. */
static void win_restore(uint32_t i, uint64_t now)
{
    struct win *w = &G.win[i];
    w->state = W_LENT;
    w->idle_since = now;
    S.putting_bytes -= WIN;
    S.windows_putting--;
    S.windows_lent++;
    S.idle_bytes += WIN;
    G.wholly_free++;
    if (!w->revoked)
        av_insert(i);
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

/* One backend put of `n` runs. Lock dropped inside. Returns the backend rc, or -ENOENT when the epoch changed. */
static int bk_put(const struct ps5wl_dmem_win_run *runs, unsigned n)
{
    uint64_t ep = G.epoch;
    int rc;
    pthread_mutex_unlock(&G.m);
    rc = G.be.put(G.be.cookie, runs, n, &ep);
    pthread_mutex_lock(&G.m);
    S.puts++;
    if (epoch_changed(ep))
        rc = -ENOENT;
    if (rc == -ENOENT)
        return rc;
    if (rc)
        S.put_failures++;
    else
        adopt_epoch(ep);
    return rc;
}

/* Put runs that never entered the table (rejected get results). Lock held. */
static void put_raw(const struct ps5wl_dmem_win_run *runs, unsigned n)
{
    unsigned i, maxr = G.cfg.put_max_runs;
    for (i = 0; i < n; i += maxr) {
        unsigned c = n - i < maxr ? n - i : maxr;
        if (bk_put(runs + i, c) == -ENOENT) {
            halt();
            return;
        }
    }
}

/* Windows sel[0..nsel) are PUTTING. Send them. Lock held, arena thread. */
static void do_put(unsigned nsel)
{
    unsigned i, nr = 0, b, maxr = G.cfg.put_max_runs;
    int halted = 0;
    uint64_t now;

    qsort(G.sel, nsel, sizeof(G.sel[0]), cmp_u32);
    for (i = 0; i < nsel; i++) {
        uint32_t wi = G.sel[i];
        const struct xext *e = &G.ext[G.win[wi].ext];
        if (nr && G.win[wi].ext == G.win[G.sel[i - 1]].ext && G.sel[i - 1] + 1 == wi) {
            G.runs[nr - 1].len += WIN;
            continue;
        }
        G.runs[nr].off = (uint64_t)wi * WIN;
        G.runs[nr].len = WIN;
        G.runs[nr].pa = e->phys + (uint64_t)wi * WIN - e->goff;
        nr++;
    }
    for (b = 0; b < nr && !halted; b += maxr) {
        unsigned c = nr - b < maxr ? nr - b : maxr, k;
        int rc = bk_put(G.runs + b, c);
        if (rc == -ENOENT) {
            halted = 1;
            break;
        }
        for (k = 0; k < c; k++)
            G.run_rc[b + k] = rc;
    }
    if (halted) {
        halt();
        return;
    }
    now = now_ns();
    for (i = 0; i < nr; i++) {
        uint32_t first = (uint32_t)(G.runs[i].off / WIN), cnt = (uint32_t)(G.runs[i].len / WIN), k;
        int rc = G.run_rc[i];
        for (k = first; k < first + cnt; k++) {
            if (rc == -EINVAL) {
                /* all-or-nothing refusal: find out which windows the core does not consider lent */
                struct ps5wl_dmem_win_run one;
                const struct xext *e = &G.ext[G.win[k].ext];
                int rc2;
                one.off = (uint64_t)k * WIN;
                one.len = WIN;
                one.pa = e->phys + one.off - e->goff;
                rc2 = bk_put(&one, 1);
                if (rc2 == -ENOENT) {
                    halt();
                    return;
                }
                if (rc2 == 0) {
                    S.put_windows++;
                    win_gone(k);
                } else if (rc2 == -EINVAL) {
                    S.put_einval_dropped++;             /* not lent after all: forget it */
                    win_gone(k);
                } else {
                    win_restore(k, now);
                    G.put_retry_at = now + (uint64_t)G.cfg.retry_ms * MS_NS;
                }
            } else if (rc == 0) {
                S.put_windows++;
                win_gone(k);
            } else {
                win_restore(k, now);
                G.put_retry_at = now + (uint64_t)G.cfg.retry_ms * MS_NS;
            }
        }
    }
    pthread_cond_broadcast(&G.alloc_cv);
}

static void select_win(uint32_t i, unsigned *nsel)
{
    struct win *w = &G.win[i];
    w->state = W_PUTTING;
    av_remove(i);
    G.wholly_free--;
    S.idle_bytes -= WIN;
    S.putting_bytes += WIN;
    S.windows_lent--;
    S.windows_putting++;
    G.sel[(*nsel)++] = i;
}

/* Pick windows to give back: revoked and free (now), reclaim (newest idle first, ignoring trim/reserve),
 * then idle trim. Lock held. Returns the number selected (state PUTTING). */
static unsigned select_put(uint64_t now)
{
    unsigned nsel = 0;
    uint32_t i;
    uint64_t want;

    if (now < G.put_retry_at)
        return 0;
    /* 1. revoked windows that are wholly free */
    for (i = G.all_head; i != NIL; i = G.win[i].all_next) {
        const struct win *w = &G.win[i];
        if (w->state == W_LENT && w->revoked && w->used == 0) {
            select_win(i, &nsel);
            S.revoke_windows++;
        }
    }
    /* 2. reclaim */
    if (G.reclaim_pending) {
        uint64_t got = (uint64_t)nsel * WIN;
        if (got < G.reclaim_pending) {
            for (i = G.all_tail; i != NIL && got < G.reclaim_pending; i = G.win[i].all_prev) {
                const struct win *w = &G.win[i];
                if (w->state == W_LENT && w->used == 0 && !w->revoked) {
                    select_win(i, &nsel);
                    S.reclaim_windows++;
                    got += WIN;
                }
            }
        }
        if (got < G.reclaim_pending) {
            G.reclaim_pending -= got;
            if (!G.reclaim_short_counted)
                S.reclaim_short++;
            G.reclaim_short_counted = 1;
        } else {
            G.reclaim_pending = 0;
        }
    }
    /* 3. idle trim, newest first, never below the keep level, only windows idle for trim_ms */
    want = G.keep_windows;
    if (G.wholly_free > want) {
        for (i = G.all_tail; i != NIL && G.wholly_free > want; i = G.win[i].all_prev) {
            const struct win *w = &G.win[i];
            if (w->state == W_LENT && w->used == 0 && (now - w->idle_since) >= G.trim_ns) {
                select_win(i, &nsel);
                S.trim_windows++;
            }
        }
    }
    return nsel;
}

/* Insert the windows of a get result. Rejected runs are appended to bad[] (put straight back). */
static unsigned take_runs(const struct ps5wl_dmem_win_run *r, unsigned n, uint64_t now,
                          struct ps5wl_dmem_win_run *bad, unsigned *nbad)   /* bad has G.nwin entries */
{
    unsigned added = 0, k;
    uint64_t total = (uint64_t)G.nwin * WIN;
    for (k = 0; k < n; k++) {
        uint64_t off = r[k].off, end;
        if ((off | r[k].len) % WIN || !r[k].len || r[k].len > total || off > total - r[k].len) {
            S.bad_runs++;
            if (*nbad < G.nwin)
                bad[(*nbad)++] = r[k];
            continue;
        }
        end = off + r[k].len;
        while (off < end) {
            uint32_t wi = (uint32_t)(off / WIN);
            const struct xext *e = &G.ext[G.win[wi].ext];
            uint64_t pend = e->goff + e->len < end ? e->goff + e->len : end;   /* split at the extent boundary */
            uint64_t pa = r[k].pa + (off - r[k].off);
            uint64_t expect = e->phys + (off - e->goff);
            if (pa != expect) {
                S.pa_mismatch++;
                if (*nbad < G.nwin) {
                    bad[*nbad].off = off;
                    bad[*nbad].len = pend - off;
                    bad[*nbad].pa = pa;
                    (*nbad)++;
                }
            } else {
                for (; off < pend; off += WIN) {
                    struct win *w;
                    wi = (uint32_t)(off / WIN);
                    w = &G.win[wi];
                    if (w->state != W_NONE) {
                        S.dup_windows++;
                        continue;
                    }
                    w->state = W_LENT;
                    w->seq = ++G.lend_seq;
                    w->idle_since = now;
                    w->used = 0;
                    w->revoked = 0;
                    memset(w->bm, 0, sizeof(w->bm));
                    all_append(wi);
                    av_insert(wi);
                    G.wholly_free++;
                    S.idle_bytes += WIN;
                    S.lent_bytes += WIN;
                    S.windows_lent++;
                    added++;
                }
            }
            off = pend;
        }
    }
    return added;
}

static void do_get(uint64_t need, int demand)
{
    struct ps5wl_dmem_win_run out[PS5WL_DMEM_MAX_RUNS];
    unsigned n = PS5WL_DMEM_MAX_RUNS, nbad = 0, added = 0;
    uint64_t ep = G.epoch, now, room = (uint64_t)G.nwin * WIN - S.lent_bytes;
    unsigned flags = demand ? 0 : G.cfg.get_flags;
    int rc;

    if (need > room)
        need = room;
    G.demand_kick = 0;
    G.oneshot = 0;
    G.wm_kick_sent = 0;
    if (!need) {                                         /* the whole table is lent */
        rc = -ENOMEM;
    } else {
        S.gets++;
        pthread_mutex_unlock(&G.m);
        rc = G.be.get(G.be.cookie, need, flags, G.cfg.get_timeout_ms, out, &n, &ep);
        pthread_mutex_lock(&G.m);
        if (rc == -ENOENT || (rc != -ENOSYS && epoch_changed(ep))) {
            halt();
            return;
        }
        if (rc == -ENOSYS && S.lent_bytes == 0 && G.be.sdk_alloc) {
            G.mode = M_FALLBACK;
            S.fallback = 1;
            pthread_cond_broadcast(&G.alloc_cv);
            return;
        }
        if (rc == -ENOSYS)
            rc = -ENOMEM;
        if (rc == 0) {
            adopt_epoch(ep);
            if (n > PS5WL_DMEM_MAX_RUNS)
                n = PS5WL_DMEM_MAX_RUNS;
            now = now_ns();
            added = take_runs(out, n, now, G.runs, &nbad);
            if (nbad)
                put_raw(G.runs, nbad);
            if (G.mode == M_DEAD)
                return;
        }
    }
    now = now_ns();
    S.get_windows += added;
    if (rc == 0 && added) {
        G.last_get = GET_OK;
        if ((uint64_t)added * WIN < need)
            G.wm_retry_at = now + (uint64_t)G.cfg.retry_ms * MS_NS;
    } else {
        S.get_failures++;
        G.get_retry_at = now + (uint64_t)G.cfg.retry_ms * MS_NS;
        if (rc == 0 || rc == -EAGAIN || rc == -EINTR || rc == -ETIMEDOUT) {
            G.last_get = GET_SOFT;
            if (G.nwaiters)
                G.demand_kick = 1;
        } else {
            G.last_get = GET_HARD;
            S.get_hard_failures++;
        }
    }
    G.get_gen++;
    pthread_cond_broadcast(&G.alloc_cv);
}

static void do_query(void)
{
    struct ps5wl_dmem_query q;
    uint64_t now;
    uint32_t i;
    unsigned k;
    int rc;

    memset(&q, 0, sizeof(q));
    q.epoch = G.epoch;
    pthread_mutex_unlock(&G.m);
    rc = G.be.query(G.be.cookie, &q);
    pthread_mutex_lock(&G.m);
    now = now_ns();
    G.last_query = now;
    S.queries++;
    if (rc == -ENOENT || (rc == 0 && epoch_changed(q.epoch))) {
        halt();
        return;
    }
    if (rc) {
        S.query_failures++;
        return;
    }
    adopt_epoch(q.epoch);
    S.deflate_wait_ms_max = q.deflate_wait_ms_max;
    /* revoke is re-evaluated from scratch on every QUERY */
    for (i = G.all_head; i != NIL; i = G.win[i].all_next) {
        struct win *w = &G.win[i];
        if (w->revoked) {
            w->revoked = 0;
            if (w->state == W_LENT && w->used < GPW)
                av_insert(i);
        }
    }
    if (q.nrevoke > PS5WL_DMEM_MAX_RUNS)
        q.nrevoke = PS5WL_DMEM_MAX_RUNS;
    for (k = 0; k < q.nrevoke; k++) {
        uint64_t off = q.revoke[k].off, end = off + q.revoke[k].len;
        uint64_t total = (uint64_t)G.nwin * WIN;
        if (end > total || end < off)
            end = total;
        for (off &= ~(WIN - 1); off < end; off += WIN) {
            struct win *w = &G.win[off / WIN];
            if (w->state != W_LENT)
                continue;
            w->revoked = 1;
            av_remove((uint32_t)(off / WIN));
            S.revokes_seen++;
            if (w->used)
                S.revokes_blocked++;
            G.wm_holdoff_until = now + (uint64_t)G.cfg.holdoff_ms * MS_NS;
        }
    }
    G.reclaim_pending = q.reclaim_bytes;
    G.reclaim_short_counted = 0;
    if (q.reclaim_bytes) {
        S.reclaim_requests++;
        G.wm_holdoff_until = now + (uint64_t)G.cfg.holdoff_ms * MS_NS;
    }
}

/* ---- arena thread ------------------------------------------------------------------------------ */

static unsigned lent_total(void) { return S.windows_lent + S.windows_putting; }

static int wanted(void) { return G.nwaiters || G.demand_kick || G.oneshot; }

/* Bytes to ask the backend for now (0 = nothing, or backing off); *wake = earliest time to look again. */
static uint64_t refill_need(uint64_t now, int *demand, uint64_t *wake)
{
    uint64_t dem = 0;
    *demand = 0;
    if (G.demand_kick || G.oneshot) {
        dem = round_win(G.demand_total + G.oneshot + G.low);
        if (now < G.get_retry_at) {
            if (!*wake || G.get_retry_at < *wake)
                *wake = G.get_retry_at;
            dem = 0;
        }
    }
    if (dem) {
        *demand = 1;
        return dem;
    }
    if (lent_total() && S.idle_bytes < G.low && G.high > S.idle_bytes) {
        uint64_t at = G.get_retry_at > G.wm_retry_at ? G.get_retry_at : G.wm_retry_at;
        if (G.wm_holdoff_until > at)
            at = G.wm_holdoff_until;
        if (now >= at)
            return round_win(G.high - S.idle_bytes);
        if (!*wake || at < *wake)
            *wake = at;
    }
    return 0;
}

static void final_put(void)
{
    unsigned nsel = 0;
    uint32_t i;
    for (i = G.all_head; i != NIL; i = G.win[i].all_next) {
        const struct win *w = &G.win[i];
        if (w->state != W_LENT)
            continue;
        if (w->used)
            S.leaked_at_fini += (uint64_t)w->used * GRAN;
        else
            select_win(i, &nsel);
    }
    if (nsel)
        do_put(nsel);
}

static void *arena_main(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&G.m);
    G.last_query = now_ns();
    if (G.be.query) {
        struct ps5wl_dmem_query q;
        int rc;
        memset(&q, 0, sizeof(q));
        pthread_mutex_unlock(&G.m);
        rc = G.be.query(G.be.cookie, &q);
        pthread_mutex_lock(&G.m);
        S.queries++;
        if (rc == -ENOSYS) {
            G.mode = M_FALLBACK;
            S.fallback = 1;
        } else if (rc == 0) {
            adopt_epoch(q.epoch);
            S.deflate_wait_ms_max = q.deflate_wait_ms_max;
        } else {
            S.query_failures++;
        }
    }
    if (G.mode == M_PROBING)
        G.mode = M_BALLOON;
    G.probed = 1;
    pthread_cond_broadcast(&G.probe_cv);

    while (!G.stop) {
        uint64_t now, wake = 0, period;
        unsigned nsel;
        uint64_t need;
        int demand;

        if (G.cb_pending) {
            G.cb_pending = 0;
            pthread_mutex_unlock(&G.m);
            G.cfg.on_epoch(G.cfg.on_epoch_cookie);
            pthread_mutex_lock(&G.m);
            continue;
        }
        if (G.mode != M_BALLOON) {
            pthread_cond_wait(&G.arena_cv, &G.m);
            continue;
        }
        now = now_ns();
        S.arena_passes++;
        G.wm_kick_sent = 0;
        if (lent_total() || wanted()) {
            period = (uint64_t)(lent_total() ? G.cfg.query_busy_ms : G.cfg.query_wanted_ms) * MS_NS;
            if (G.be.query && now >= G.last_query + period) {
                do_query();
                continue;
            }
            if (G.be.query)
                wake = G.last_query + period;
        }
        nsel = select_put(now);
        if (nsel) {
            do_put(nsel);
            continue;
        }
        need = refill_need(now, &demand, &wake);
        if (need) {
            do_get(need, demand);
            continue;
        }
        /* sleep until the nearest deadline: trim, put retry, query, get retry */
        if (now < G.put_retry_at) {
            if (!wake || G.put_retry_at < wake)
                wake = G.put_retry_at;
        } else if (G.wholly_free > G.keep_windows) {
            uint32_t i;
            for (i = G.all_head; i != NIL; i = G.win[i].all_next) {
                const struct win *w = &G.win[i];
                if (w->state == W_LENT && w->used == 0) {
                    uint64_t due = w->idle_since + G.trim_ns;
                    if (!wake || due < wake)
                        wake = due;
                }
            }
        }
        if (wake) {
            struct timespec ts;
            abs_ts(wake, &ts);
            pthread_cond_timedwait(&G.arena_cv, &G.m, &ts);
        } else {
            pthread_cond_wait(&G.arena_cv, &G.m);
        }
    }
    if (G.mode == M_BALLOON)
        final_put();
    pthread_mutex_unlock(&G.m);
    return NULL;
}

/* ---- init / fini / stats ----------------------------------------------------------------------- */

void ps5wl_dmem_config_default(struct ps5wl_dmem_config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->low_bytes = UINT64_C(32) << 20;
    cfg->high_bytes = UINT64_C(128) << 20;
    cfg->reserve_bytes = UINT64_C(64) << 20;
    cfg->trim_ms = 10000;
    cfg->query_busy_ms = 250;
    cfg->query_wanted_ms = 1000;
    cfg->get_timeout_ms = 250;
    cfg->retry_ms = 100;
    cfg->holdoff_ms = 2000;
    cfg->put_max_runs = PS5WL_DMEM_MAX_RUNS;
}

static void teardown(void)
{
    free(G.win);
    free(G.ext);
    free(G.sel);
    free(G.runs);
    free(G.run_rc);
    G.win = NULL;
    G.ext = NULL;
    G.sel = NULL;
    G.runs = NULL;
    G.run_rc = NULL;
}

int ps5wl_dmem_init(const struct ps5wl_dmem_backend *be, const struct ps5wl_dmem_ext *ext, unsigned next,
                    const struct ps5wl_dmem_config *cfg)
{
    pthread_condattr_t ca;
    uint64_t total = 0;
    unsigned j, k;
    int rc;

    if (G.inited)
        return -EBUSY;
    if (!be || (!be->get && !be->sdk_alloc))
        return -EINVAL;
    if (be->get) {
        if (!ext || !next || !be->put)
            return -EINVAL;
        for (j = 0; j < next; j++) {
            if (!ext[j].len || ext[j].phys % WIN || (j + 1 < next && ext[j].len % WIN) ||
                ext[j].phys + ext[j].len < ext[j].phys || total + ext[j].len < total)
                return -EINVAL;
            for (k = 0; k < j; k++)
                if (ext[j].phys < ext[k].phys + ext[k].len && ext[k].phys < ext[j].phys + ext[j].len)
                    return -EINVAL;
            total += ext[j].len;
        }
        if (total / WIN == 0 || total / WIN >= NIL)
            return -EINVAL;
    }

    memset(&G, 0, sizeof(G));
    memset(&S, 0, sizeof(S));
    G.be = *be;
    if (cfg)
        G.cfg = *cfg;
    else
        ps5wl_dmem_config_default(&G.cfg);
    if (G.cfg.high_bytes < G.cfg.low_bytes)
        G.cfg.high_bytes = G.cfg.low_bytes;
    if (!G.cfg.put_max_runs || G.cfg.put_max_runs > PS5WL_DMEM_MAX_RUNS)
        G.cfg.put_max_runs = PS5WL_DMEM_MAX_RUNS;
    if (!G.cfg.query_busy_ms) G.cfg.query_busy_ms = 1;
    if (!G.cfg.query_wanted_ms) G.cfg.query_wanted_ms = 1;
    if (!G.cfg.retry_ms) G.cfg.retry_ms = 1;
    G.low = G.cfg.low_bytes;
    G.high = G.cfg.high_bytes;
    G.trim_ns = (uint64_t)G.cfg.trim_ms * MS_NS;
    {
        uint64_t keep = G.cfg.reserve_bytes > G.low ? G.cfg.reserve_bytes : G.low;
        G.keep_windows = (keep + WIN - 1) / WIN;
    }
    G.all_head = G.all_tail = G.av_head = G.av_tail = NIL;
    G.mode = M_PROBING;

    if (be->get) {
        uint64_t goff = 0;
        G.next = next;
        G.ext = calloc(next, sizeof(*G.ext));
        G.nwin = (uint32_t)(total / WIN);
        G.win = calloc(G.nwin, sizeof(*G.win));
        G.sel = calloc(G.nwin, sizeof(*G.sel));
        G.runs = calloc(G.nwin, sizeof(*G.runs));
        G.run_rc = calloc(G.nwin, sizeof(*G.run_rc));
        if (!G.ext || !G.win || !G.sel || !G.runs || !G.run_rc) {
            teardown();
            return -ENOMEM;
        }
        for (j = 0; j < next; j++) {
            uint32_t w0, w1, w;
            G.ext[j].phys = ext[j].phys;
            G.ext[j].len = ext[j].len & ~(WIN - 1);           /* a partial tail window is not lendable */
            G.ext[j].goff = goff;
            w0 = (uint32_t)(goff / WIN);
            w1 = (uint32_t)((goff + G.ext[j].len) / WIN);
            for (w = w0; w < w1; w++)
                G.win[w].ext = (uint16_t)j;
            goff += ext[j].len;                              /* guest offsets use the full extent length */
        }
    } else {
        G.mode = M_FALLBACK;
        S.fallback = 1;
    }

    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_mutex_init(&G.m, NULL);
    pthread_cond_init(&G.arena_cv, &ca);
    pthread_cond_init(&G.alloc_cv, &ca);
    pthread_cond_init(&G.probe_cv, &ca);
    pthread_condattr_destroy(&ca);

    if (G.mode == M_PROBING) {
        rc = pthread_create(&G.thr, NULL, arena_main, NULL);
        if (rc) {
            pthread_mutex_destroy(&G.m);
            pthread_cond_destroy(&G.arena_cv);
            pthread_cond_destroy(&G.alloc_cv);
            pthread_cond_destroy(&G.probe_cv);
            teardown();
            return -rc;
        }
        G.have_thr = 1;
        pthread_mutex_lock(&G.m);
        while (!G.probed)
            pthread_cond_wait(&G.probe_cv, &G.m);
        pthread_mutex_unlock(&G.m);
        if (G.mode == M_FALLBACK && !G.be.sdk_alloc) {
            G.inited = 1;
            ps5wl_dmem_fini();
            return -ENOSYS;
        }
    }
    G.inited = 1;
    return 0;
}

void ps5wl_dmem_fini(void)
{
    if (!G.inited)
        return;
    pthread_mutex_lock(&G.m);
    G.stop = 1;
    pthread_cond_broadcast(&G.arena_cv);
    pthread_cond_broadcast(&G.alloc_cv);
    pthread_mutex_unlock(&G.m);
    if (G.have_thr)
        pthread_join(G.thr, NULL);
    pthread_mutex_destroy(&G.m);
    pthread_cond_destroy(&G.arena_cv);
    pthread_cond_destroy(&G.alloc_cv);
    pthread_cond_destroy(&G.probe_cv);
    teardown();
    G.inited = 0;
}

void ps5wl_dmem_stats_get(struct ps5wl_dmem_stats *out)
{
    if (G.inited) {
        pthread_mutex_lock(&G.m);
        *out = S;
        pthread_mutex_unlock(&G.m);
    } else {
        *out = S;
    }
}
