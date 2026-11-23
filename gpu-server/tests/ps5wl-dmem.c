/* Host tests of the gpud direct-memory arena (gpu-server/dmem) over a FAKE BALLOON.
 *
 * The fake implements the window state machine of ~/lkl-kernel/docs/PS5_GPU_BALLOON.md section 3
 * (GUEST / BALLOONED / LENT / REVOKING, inflate on GET up to a fake guest limit, partial grants, EAGAIN,
 * epoch bump, revoke injection) and checks the invariants the arena must keep:
 *   - touch check: every byte handed out lies in a window the fake holds LENT (or REVOKING = still ours)
 *     at alloc time and at free time, and inside one donation extent;
 *   - no granule is handed out twice (shadow table); no window is lent twice;
 *   - free before PUT: a PUT never contains a granule that is still allocated;
 *   - a window the fake has already taken back (PUT point of no return) is never handed out.
 * A violation prints and _exit(1)s, so the mutants (ps5wl-dmem-mutants.py) die on the first one.
 *
 *   cc -std=gnu11 -Wall -Wextra -Werror -O2 -pthread -I gpu-server/dmem gpu-server/tests/ps5wl-dmem.c \
 *      gpu-server/dmem/ps5wl_dmem.c -o ps5wl-dmem-test && ./ps5wl-dmem-test [latency]
 */
#define _GNU_SOURCE
#include "ps5wl_dmem.h"

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MIB (UINT64_C(1) << 20)
#define KIB (UINT64_C(1) << 10)
#define WIN PS5WL_DMEM_WINDOW
#define GRAN PS5WL_DMEM_GRANULE
#define NW_MAX 6144

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(NULL);
    _exit(1);
}

#define CHECK(c) do { if (!(c)) die("FAIL %s:%d: %s", __FILE__, __LINE__, #c); } while (0)

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static uint64_t ms_since(uint64_t t0) { return (mono_ns() - t0) / 1000000u; }

#define WAIT_UNTIL(expr, ms) ({                                                              \
    uint64_t _dl = mono_ns() + (uint64_t)(ms) * 1000000u;                                    \
    int _ok = 0;                                                                             \
    for (;;) {                                                                               \
        if (expr) { _ok = 1; break; }                                                        \
        if (mono_ns() >= _dl) break;                                                         \
        usleep(2000);                                                                        \
    }                                                                                        \
    _ok; })

static void sleep_ms(unsigned ms) { usleep(ms * 1000u); }

/* ------------------------------------------------------------------------------------------------- */
/* fake balloon                                                                                      */

enum { ST_GUEST = 0, ST_BALLOONED, ST_LENT, ST_REVOKING };
enum { L_SINGLE, L_TWO_DISC, L_THREE };

static struct fake {
    pthread_mutex_t m;
    pthread_cond_t cv;
    unsigned nwin;
    struct ps5wl_dmem_ext ext[4];
    uint64_t goff[4];
    unsigned next;
    uint8_t st[NW_MAX];
    uint64_t bseq[NW_MAX];
    uint64_t bctr;
    uint64_t epoch;
    unsigned limit;                     /* max windows that are not GUEST (the guest keeps its floor) */
    int grant_desc;                     /* inflate highest offsets first */
    unsigned grant_cap;                 /* windows per GET (0 = no cap) */
    int eagain, hard_enomem, enosys_get, enosys_query, put_enoent, coalesce_force, epoch_on_get;
    unsigned wrong_pa_once;             /* window index + 1 whose pa is wrong in the next grant (0 = none) */
    uint32_t force_list[8];
    unsigned nforce;
    uint64_t reclaim;
    int gate_on, put_in_flight;
    unsigned gets, puts, queries, put_windows, flags_seen;
    uint64_t first_put_off;
    unsigned first_put_set;
    uint8_t live[NW_MAX * 128];         /* shadow: granule allocated by the test (what the arena handed out) */
    uint64_t sdk_next;
    struct { uint64_t dmem, len; int live; } sdk[256];
    unsigned sdk_allocs, sdk_frees;
} F;

static void fk_lock(void) { pthread_mutex_lock(&F.m); }
static void fk_unlock(void) { pthread_mutex_unlock(&F.m); }
static void fk_wake(void) { pthread_cond_broadcast(&F.cv); }

static uint64_t fk_phys_of(uint64_t off)
{
    unsigned j;
    for (j = F.next; j-- > 0;)
        if (off >= F.goff[j])
            return F.ext[j].phys + (off - F.goff[j]);
    die("fk_phys_of");
    return 0;
}

static unsigned fk_count(int st)
{
    unsigned i, n = 0;
    fk_lock();
    for (i = 0; i < F.nwin; i++)
        n += F.st[i] == st;
    fk_unlock();
    return n;
}

static unsigned fk_owned(void) { return fk_count(ST_LENT) + fk_count(ST_REVOKING); }

static int fk_state(unsigned w)
{
    int s;
    fk_lock();
    s = F.st[w];
    fk_unlock();
    return s;
}

static unsigned fk_gets(void) { unsigned v; fk_lock(); v = F.gets; fk_unlock(); return v; }
static unsigned fk_puts(void) { unsigned v; fk_lock(); v = F.puts; fk_unlock(); return v; }
static unsigned fk_put_windows(void) { unsigned v; fk_lock(); v = F.put_windows; fk_unlock(); return v; }

static void fk_reset(int layout, unsigned nwin, unsigned limit)
{
    unsigned j;
    uint64_t g = 0;
    memset(&F, 0, sizeof(F));
    pthread_mutex_init(&F.m, NULL);
    pthread_cond_init(&F.cv, NULL);
    switch (layout) {
    case L_SINGLE:
        F.next = 1;
        F.ext[0].phys = UINT64_C(0x100000000);
        F.ext[0].len = (uint64_t)nwin * WIN;
        break;
    case L_TWO_DISC:
        F.next = 2;
        nwin = 16;
        F.ext[0].phys = UINT64_C(0x100000000);
        F.ext[0].len = 16 * MIB;
        F.ext[1].phys = UINT64_C(0x300000000);
        F.ext[1].len = 16 * MIB;
        break;
    default:
        F.next = 3;
        nwin = 12;
        F.ext[0].phys = UINT64_C(0x100000000);
        F.ext[0].len = 8 * MIB;
        F.ext[1].phys = UINT64_C(0x100800000);          /* physically adjacent to ext 0 */
        F.ext[1].len = 8 * MIB;
        F.ext[2].phys = UINT64_C(0x300000000);
        F.ext[2].len = 8 * MIB;
        break;
    }
    for (j = 0; j < F.next; j++) {
        F.goff[j] = g;
        g += F.ext[j].len;
    }
    F.nwin = nwin;
    F.limit = limit;
    F.epoch = 7;
    F.sdk_next = UINT64_C(0x800000000);
}

static void fk_preballoon(unsigned n)
{
    unsigned i;
    for (i = 0; i < n; i++) {
        F.st[i] = ST_BALLOONED;
        F.bseq[i] = ++F.bctr;
    }
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static int fk_get(void *c, uint64_t bytes, unsigned flags, unsigned tmo, struct ps5wl_dmem_win_run *out,
                  unsigned *nout, uint64_t *ep)
{
    unsigned want = (unsigned)(bytes / WIN), ncap = *nout, i, nsel = 0, nruns = 0, k;
    uint32_t sel[NW_MAX];
    uint64_t prev_pa = 0, run_end = 0;
    int cur = 0;
    (void)c; (void)tmo;
    if (bytes % WIN || !bytes)
        die("GET of %llu bytes (not a window multiple)", (unsigned long long)bytes);
    fk_lock();
    F.gets++;
    F.flags_seen |= 1u << (flags & 1);
    *ep = F.epoch;
    *nout = 0;
    if (F.enosys_get) { fk_unlock(); fk_wake(); return -ENOSYS; }
    if (F.eagain > 0) { F.eagain--; fk_unlock(); fk_wake(); return -EAGAIN; }
    if (F.hard_enomem) { fk_unlock(); fk_wake(); return -ENOMEM; }
    if (F.nforce) {
        for (i = 0; i < F.nforce; i++) {
            uint32_t w = F.force_list[i];
            if (F.st[w] == ST_GUEST) {
                F.st[w] = ST_BALLOONED;
                F.bseq[w] = ++F.bctr;
            }
            if (F.st[w] != ST_BALLOONED)
                die("forced window %u not grantable", w);
            sel[nsel++] = w;
        }
        F.nforce = 0;
    } else {
        unsigned bal = 0, nonguest = 0;
        for (i = 0; i < F.nwin; i++) {
            bal += F.st[i] == ST_BALLOONED;
            nonguest += F.st[i] != ST_GUEST;
        }
        if (!(flags & PS5WL_DMEM_GET_NO_RAISE) && bal < want) {
            for (k = 0; k < F.nwin && bal < want && nonguest < F.limit; k++) {
                unsigned w = F.grant_desc ? F.nwin - 1 - k : k;
                if (F.st[w] == ST_GUEST) {
                    F.st[w] = ST_BALLOONED;
                    F.bseq[w] = ++F.bctr;
                    bal++;
                    nonguest++;
                }
            }
        }
        while (nsel < want && (!F.grant_cap || nsel < F.grant_cap)) {
            int best = -1;
            for (i = 0; i < F.nwin; i++)
                if (F.st[i] == ST_BALLOONED && (best < 0 || F.bseq[i] < F.bseq[best]))
                    best = (int)i;
            if (best < 0)
                break;
            F.st[best] = ST_LENT;
            sel[nsel++] = (uint32_t)best;
        }
        for (i = 0; i < nsel; i++)
            F.st[sel[i]] = ST_BALLOONED;
    }
    qsort(sel, nsel, sizeof(sel[0]), cmp_u32);
    for (i = 0; i < nsel; i++) {
        uint64_t off = (uint64_t)sel[i] * WIN, pa = fk_phys_of(off);
        int wrong = F.wrong_pa_once && F.wrong_pa_once - 1 == sel[i];
        int join = cur && off == run_end && !wrong && (F.coalesce_force || pa == prev_pa + WIN);
        if (join) {
            out[nruns - 1].len += WIN;
        } else {
            if (nruns == ncap)
                break;
            out[nruns].off = off;
            out[nruns].len = WIN;
            out[nruns].pa = wrong ? pa + 0x4000 : pa;
            nruns++;
            cur = !wrong;
        }
        F.st[sel[i]] = ST_LENT;
        prev_pa = pa;
        run_end = off + WIN;
    }
    F.wrong_pa_once = 0;
    *nout = nruns;
    if (F.epoch_on_get) {
        F.epoch_on_get = 0;
        F.epoch++;
        memset(F.st, 0, sizeof(F.st));
        *ep = F.epoch;
    }
    fk_unlock();
    fk_wake();
    (void)c;
    return 0;
}

static int fk_put(void *c, const struct ps5wl_dmem_win_run *runs, unsigned n, uint64_t *ep)
{
    unsigned r;
    uint64_t o;
    (void)c;
    fk_lock();
    F.puts++;
    *ep = F.epoch;
    if (F.put_enoent) { fk_unlock(); fk_wake(); return -ENOENT; }
    for (r = 0; r < n; r++) {
        if ((runs[r].off | runs[r].len) % WIN || !runs[r].len)
            die("PUT run not window aligned");
        for (o = runs[r].off; o < runs[r].off + runs[r].len; o += WIN) {
            if (o / WIN >= F.nwin || (F.st[o / WIN] != ST_LENT && F.st[o / WIN] != ST_REVOKING)) {
                fk_unlock();
                fk_wake();
                return -EINVAL;                                   /* not lent: no side effects */
            }
        }
    }
    for (r = 0; r < n; r++) {
        for (o = runs[r].off; o < runs[r].off + runs[r].len; o += GRAN)
            if (F.live[o / GRAN])
                die("PUT of a window with a live allocation (off %llx)", (unsigned long long)o);
    }
    for (r = 0; r < n; r++) {
        for (o = runs[r].off; o < runs[r].off + runs[r].len; o += WIN) {
            F.st[o / WIN] = F.st[o / WIN] == ST_REVOKING ? ST_GUEST : ST_BALLOONED;   /* point of no return */
            F.put_windows++;
        }
    }
    if (!F.first_put_set) {
        F.first_put_set = 1;
        F.first_put_off = runs[0].off;
    }
    if (F.gate_on) {
        F.put_in_flight = 1;
        fk_wake();
        while (F.gate_on)
            pthread_cond_wait(&F.cv, &F.m);
        F.put_in_flight = 0;
    }
    fk_unlock();
    fk_wake();
    return 0;
}

static int fk_query(void *c, struct ps5wl_dmem_query *q)
{
    unsigned i, n = 0;
    (void)c;
    fk_lock();
    F.queries++;
    if (F.enosys_query) { fk_unlock(); fk_wake(); return -ENOSYS; }
    q->epoch = F.epoch;
    q->reclaim_bytes = F.reclaim;
    q->deflate_wait_ms_max = 7;
    for (i = 0; i < F.nwin && n < PS5WL_DMEM_MAX_RUNS; i++) {
        if (F.st[i] != ST_REVOKING)
            continue;
        if (n && q->revoke[n - 1].off + q->revoke[n - 1].len == (uint64_t)i * WIN)
            q->revoke[n - 1].len += WIN;
        else {
            q->revoke[n].off = (uint64_t)i * WIN;
            q->revoke[n].len = WIN;
            n++;
        }
    }
    q->nrevoke = n;
    fk_unlock();
    fk_wake();
    return 0;
}

static int fk_sdk_alloc(void *c, uint64_t bytes, uint64_t align, uint64_t *dmem)
{
    uint64_t d;
    unsigned i;
    (void)c;
    fk_lock();
    d = (F.sdk_next + align - 1) & ~(align - 1);
    F.sdk_next = d + bytes;
    for (i = 0; i < 256; i++)
        if (!F.sdk[i].live) {
            F.sdk[i].dmem = d;
            F.sdk[i].len = bytes;
            F.sdk[i].live = 1;
            break;
        }
    F.sdk_allocs++;
    fk_unlock();
    *dmem = d;
    return i < 256 ? 0 : -ENOMEM;
}

static int fk_sdk_free(void *c, uint64_t dmem, uint64_t bytes)
{
    unsigned i;
    int rc = -ENOENT;
    (void)c;
    fk_lock();
    for (i = 0; i < 256; i++)
        if (F.sdk[i].live && F.sdk[i].dmem == dmem && F.sdk[i].len == bytes) {
            F.sdk[i].live = 0;
            F.sdk_frees++;
            rc = 0;
            break;
        }
    fk_unlock();
    return rc;
}

static void fk_revoke(unsigned w)
{
    fk_lock();
    if (F.st[w] == ST_LENT)
        F.st[w] = ST_REVOKING;
    fk_unlock();
}

static void fk_bump_epoch(void)
{
    fk_lock();
    F.epoch++;
    memset(F.st, 0, sizeof(F.st));            /* the core dropped its table */
    fk_unlock();
}

/* ------------------------------------------------------------------------------------------------- */
/* shadow ownership + touch check                                                                    */

static int locate(uint64_t dmem, uint64_t len, uint64_t *goff)
{
    unsigned j;
    for (j = 0; j < F.next; j++)
        if (dmem >= F.ext[j].phys && dmem + len <= F.ext[j].phys + F.ext[j].len) {
            *goff = F.goff[j] + (dmem - F.ext[j].phys);
            return 0;
        }
    return -1;
}

static void touch_check(const struct ps5wl_dmem_run *r, const char *what)
{
    uint64_t goff, o;
    fk_lock();
    if (locate(r->dmem, r->len, &goff))
        die("%s: run [%llx,+%llx) is outside one donation extent", what, (unsigned long long)r->dmem,
            (unsigned long long)r->len);
    for (o = goff & ~(WIN - 1); o < goff + r->len; o += WIN) {
        int s = F.st[o / WIN];
        if (s != ST_LENT && s != ST_REVOKING)
            die("%s: run [%llx,+%llx) touches window %llu in state %d (not held by gpud)", what,
                (unsigned long long)r->dmem, (unsigned long long)r->len, (unsigned long long)(o / WIN), s);
    }
    fk_unlock();
}

static void shadow_mark(const struct ps5wl_dmem_run *r)
{
    uint64_t goff, o;
    fk_lock();
    if (locate(r->dmem, r->len, &goff))
        die("alloc: run outside every extent");
    for (o = goff; o < goff + r->len; o += GRAN) {
        if (F.live[o / GRAN])
            die("granule %llu handed out twice", (unsigned long long)(o / GRAN));
        F.live[o / GRAN] = 1;
    }
    fk_unlock();
}

static void shadow_clear(const struct ps5wl_dmem_run *r)
{
    uint64_t goff, o;
    fk_lock();
    if (locate(r->dmem, r->len, &goff))
        die("free: run outside every extent");
    for (o = goff; o < goff + r->len; o += GRAN) {
        if (!F.live[o / GRAN])
            die("free of a granule the test does not hold");
        F.live[o / GRAN] = 0;
    }
    fk_unlock();
}

static int t_alloc(uint64_t bytes, uint64_t align, unsigned flags, unsigned tmo, struct ps5wl_dmem_run *runs,
                   unsigned maxruns, unsigned *n)
{
    unsigned i;
    uint64_t sum = 0;
    int rc = ps5wl_dmem_alloc(bytes, align, flags, tmo, runs, maxruns, n);
    if (rc)
        return rc;
    CHECK(*n >= 1 && *n <= maxruns);
    for (i = 0; i < *n; i++) {
        CHECK(runs[i].dmem % align == 0);
        CHECK(runs[i].len % GRAN == 0 && runs[i].len);
        sum += runs[i].len;
        shadow_mark(&runs[i]);
        touch_check(&runs[i], "alloc");
    }
    CHECK(sum == bytes);
    return 0;
}

static void t_free(const struct ps5wl_dmem_run *runs, unsigned n)
{
    unsigned i;
    int rc;
    for (i = 0; i < n; i++) {
        touch_check(&runs[i], "free");
        shadow_clear(&runs[i]);                 /* before the arena may PUT it */
    }
    rc = ps5wl_dmem_free(runs, n);
    CHECK(rc == 0);
}

static struct ps5wl_dmem_run sub(struct ps5wl_dmem_run r, uint64_t off, uint64_t len)
{
    struct ps5wl_dmem_run s;
    CHECK(off + len <= r.len);
    s.dmem = r.dmem + off;
    s.len = len;
    return s;
}

static uint64_t goff_of(const struct ps5wl_dmem_run *r)
{
    uint64_t g;
    fk_lock();
    CHECK(locate(r->dmem, r->len, &g) == 0);
    fk_unlock();
    return g;
}

static unsigned win_of(const struct ps5wl_dmem_run *r) { return (unsigned)(goff_of(r) / WIN); }
static unsigned gran_in_win(const struct ps5wl_dmem_run *r) { return (unsigned)((goff_of(r) % WIN) / GRAN); }

/* ------------------------------------------------------------------------------------------------- */
/* arena set-up                                                                                      */

static int epoch_cb_count;
static void on_epoch(void *cookie) { (void)cookie; __atomic_add_fetch(&epoch_cb_count, 1, __ATOMIC_SEQ_CST); }

static struct ps5wl_dmem_config cfg0(void)
{
    struct ps5wl_dmem_config c;
    ps5wl_dmem_config_default(&c);
    c.low_bytes = c.high_bytes = c.reserve_bytes = 0;
    c.trim_ms = 600000;
    c.query_busy_ms = 20;
    c.query_wanted_ms = 20;
    c.get_timeout_ms = 20;
    c.retry_ms = 5;
    c.holdoff_ms = 100;
    c.on_epoch = on_epoch;
    return c;
}

static struct ps5wl_dmem_backend be_full(void)
{
    struct ps5wl_dmem_backend b;
    memset(&b, 0, sizeof(b));
    b.get = fk_get;
    b.put = fk_put;
    b.query = fk_query;
    b.sdk_alloc = fk_sdk_alloc;
    b.sdk_free = fk_sdk_free;
    return b;
}

static void up(const struct ps5wl_dmem_config *c)
{
    struct ps5wl_dmem_backend b = be_full();
    epoch_cb_count = 0;
    CHECK(ps5wl_dmem_init(&b, F.ext, F.next, c) == 0);
}

static void down(void) { ps5wl_dmem_fini(); }

static struct ps5wl_dmem_stats stats(void)
{
    struct ps5wl_dmem_stats s;
    ps5wl_dmem_stats_get(&s);
    return s;
}

static void stats_consistent(void)
{
    struct ps5wl_dmem_stats s = stats();
    CHECK(s.lent_bytes == s.used_bytes + s.idle_bytes + s.putting_bytes);
    CHECK(s.dup_windows == 0);
}

static int stat_used_is(uint64_t v) { return stats().used_bytes == v; }

static unsigned rnd(uint64_t *s)
{
    uint64_t x = *s;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    *s = x;
    return (unsigned)(x >> 11);
}

/* ------------------------------------------------------------------------------------------------- */
/* tests                                                                                             */

static void test_basic(void)
{
    static const struct { uint64_t sz, al; } cases[] = {
        { 16 * KIB, 16 * KIB }, { 32 * KIB, 32 * KIB }, { 48 * KIB, 16 * KIB }, { 64 * KIB, 64 * KIB },
        { 256 * KIB, 256 * KIB }, { MIB, MIB }, { 16 * KIB, 2 * MIB }, { 512 * KIB, 512 * KIB }, { 2 * MIB, 2 * MIB },
    };
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_run held[16], r[4];
    unsigned i, n, nh = 0;
    uint64_t sum = 0;
    struct ps5wl_dmem_stats s;

    fk_reset(L_SINGLE, 32, 32);
    up(&c);
    CHECK(fk_gets() == 0);                         /* nothing wanted, nothing lent: no backend traffic */
    s = stats();
    CHECK(s.lent_bytes == 0 && !s.fallback && !s.dead && s.epoch == 7);
    CHECK(t_alloc(16 * KIB, 16 * KIB, 0, 2000, r, 1, &n) == 0 && n == 1);
    CHECK(fk_owned() == 1 && fk_gets() >= 1);
    held[nh++] = r[0];
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CHECK(t_alloc(cases[i].sz, cases[i].al, 0, 2000, r, 1, &n) == 0 && n == 1);
        held[nh++] = r[0];
    }
    for (i = 0; i < nh; i++)
        sum += held[i].len;
    s = stats();
    CHECK(s.used_bytes == sum);
    stats_consistent();
    CHECK(s.lent_bytes == (uint64_t)fk_owned() * WIN);
    /* invalid arguments */
    CHECK(ps5wl_dmem_alloc(100, 16 * KIB, 0, 0, r, 1, &n) == -EINVAL);
    CHECK(ps5wl_dmem_alloc(16 * KIB, 3 * 16 * KIB, 0, 0, r, 1, &n) == -EINVAL);
    CHECK(ps5wl_dmem_alloc(16 * KIB, 4 * KIB, 0, 0, r, 1, &n) == -EINVAL);
    CHECK(ps5wl_dmem_alloc(16 * KIB, 4 * MIB, 0, 0, r, 1, &n) == -EINVAL);
    CHECK(ps5wl_dmem_alloc(0, 16 * KIB, 0, 0, r, 1, &n) == -EINVAL);
    CHECK(ps5wl_dmem_alloc(16 * KIB, 16 * KIB, 0, 0, r, 0, &n) == -EINVAL);
    for (i = 0; i < nh; i++)
        t_free(&held[i], 1);
    s = stats();
    CHECK(s.used_bytes == 0 && s.idle_bytes == s.lent_bytes);
    /* a double free is refused and changes nothing */
    CHECK(ps5wl_dmem_free(&held[0], 1) == -EINVAL);
    CHECK(stats().bad_frees == 1 && stats().used_bytes == 0);
    stats_consistent();
    down();
    CHECK(fk_owned() == 0 && fk_puts() >= 1);      /* fini gave every free window back */
}

static void test_beyond_initial(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_run r[24][1];
    unsigned i, n;
    unsigned g0;

    fk_reset(L_SINGLE, 64, 64);
    up(&c);
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, r[0], 1, &n) == 0);
    g0 = fk_gets();
    CHECK(g0 == 1 && fk_owned() == 1);
    for (i = 1; i < 24; i++)
        CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, r[i], 1, &n) == 0);
    CHECK(fk_gets() > g0);                         /* allocating past what was lent raised more GETs */
    CHECK(fk_owned() >= 24);
    for (i = 0; i < 24; i++)
        t_free(r[i], 1);
    stats_consistent();
    down();
}

static void test_oldest_first(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_run r[129], x;
    unsigned i, n;

    fk_reset(L_SINGLE, 32, 32);
    F.grant_desc = 1;                              /* oldest lend = highest offset */
    up(&c);
    for (i = 0; i < 129; i++)
        CHECK(t_alloc(16 * KIB, 16 * KIB, 0, 2000, &r[i], 1, &n) == 0);
    for (i = 0; i < 128; i++)
        CHECK(win_of(&r[i]) == 31);
    CHECK(win_of(&r[128]) == 30);                  /* the second window was lent after the first filled */
    t_free(&r[4], 1);
    CHECK(t_alloc(16 * KIB, 16 * KIB, 0, 2000, &x, 1, &n) == 0);
    CHECK(win_of(&x) == 31 && gran_in_win(&x) == 4);   /* oldest window's hole, not the newer window's free space */
    for (i = 0; i < 129; i++)
        if (i != 4)
            t_free(&r[i], 1);
    t_free(&x, 1);
    down();
}

static void test_bestfit_align(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_run a, b, cc, d, e, x, y, z;
    unsigned n;

    fk_reset(L_SINGLE, 8, 8);
    up(&c);
    CHECK(t_alloc(16 * KIB, 16 * KIB, 0, 2000, &a, 1, &n) == 0);
    CHECK(t_alloc(32 * KIB, 16 * KIB, 0, 2000, &b, 1, &n) == 0);
    CHECK(t_alloc(16 * KIB, 16 * KIB, 0, 2000, &cc, 1, &n) == 0);
    CHECK(t_alloc(64 * KIB, 16 * KIB, 0, 2000, &d, 1, &n) == 0);
    CHECK(t_alloc(16 * KIB, 16 * KIB, 0, 2000, &e, 1, &n) == 0);
    CHECK(gran_in_win(&a) == 0 && gran_in_win(&b) == 1 && gran_in_win(&cc) == 3 && gran_in_win(&d) == 4 &&
          gran_in_win(&e) == 8);
    CHECK(fk_gets() == 1);                          /* all in the one lent window */
    t_free(&b, 1);
    t_free(&d, 1);
    /* holes: [1,3) len 2, [4,8) len 4, tail [9,128) */
    CHECK(t_alloc(32 * KIB, 16 * KIB, 0, 2000, &x, 1, &n) == 0);
    CHECK(gran_in_win(&x) == 1);                    /* best fit = the 2-granule hole */
    CHECK(t_alloc(48 * KIB, 16 * KIB, 0, 2000, &y, 1, &n) == 0);
    CHECK(gran_in_win(&y) == 4);                    /* the 4-granule hole beats the tail */
    CHECK(t_alloc(32 * KIB, 32 * KIB, 0, 2000, &z, 1, &n) == 0);
    CHECK(gran_in_win(&z) == 10 && z.dmem % (32 * KIB) == 0);   /* alignment skips granule 9 */
    t_free(&a, 1); t_free(&cc, 1); t_free(&e, 1); t_free(&x, 1); t_free(&y, 1); t_free(&z, 1);
    down();
}

static void test_coalesce(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_run r[128], big;
    unsigned i, n, g0;

    fk_reset(L_SINGLE, 8, 8);
    up(&c);
    for (i = 0; i < 128; i++)
        CHECK(t_alloc(16 * KIB, 16 * KIB, 0, 2000, &r[i], 1, &n) == 0);
    CHECK(fk_gets() == 1);
    for (i = 0; i < 128; i += 2)
        t_free(&r[i], 1);
    for (i = 1; i < 128; i += 2)
        t_free(&r[i], 1);
    g0 = fk_gets();
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &big, 1, &n) == 0);
    CHECK(n == 1 && big.len == 2 * MIB && fk_gets() == g0);     /* freed granules coalesced into the whole window */
    t_free(&big, 1);
    down();
}

static void test_multiwindow(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_run r[1];
    unsigned n;

    fk_reset(L_SINGLE, 32, 32);
    up(&c);
    CHECK(t_alloc(6 * MIB, 2 * MIB, 0, 2000, r, 1, &n) == 0);
    CHECK(n == 1 && r[0].len == 6 * MIB);
    CHECK(fk_owned() == 3);
    t_free(r, 1);
    CHECK(t_alloc(5 * MIB + 16 * KIB, 16 * KIB, 0, 2000, r, 1, &n) == 0);
    CHECK(n == 1);
    t_free(r, 1);
    down();
}

static void test_split(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_run w[4], big[8];
    unsigned i, n;
    uint64_t sum = 0;

    fk_reset(L_SINGLE, 4, 4);
    up(&c);
    for (i = 0; i < 4; i++)
        CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &w[i], 1, &n) == 0);
    for (i = 0; i < 4; i++) {                       /* pin granules 0, 64 and 127 of every window */
        struct ps5wl_dmem_run lo = sub(w[i], GRAN, 63 * GRAN), hi = sub(w[i], 65 * GRAN, 62 * GRAN);
        t_free(&lo, 1);
        t_free(&hi, 1);
    }
    CHECK(t_alloc(3 * MIB, 16 * KIB, 0, 60, big, 8, &n) == -ENOMEM);
    CHECK(t_alloc(3 * MIB, 16 * KIB, PS5WL_DMEM_ALLOW_SPLIT, 60, big, 3, &n) == -ENOMEM);
    CHECK(stats().used_bytes == 12 * GRAN);
    CHECK(t_alloc(3 * MIB, 16 * KIB, PS5WL_DMEM_ALLOW_SPLIT, 60, big, 8, &n) == 0);
    CHECK(n >= 4);
    for (i = 0; i < n; i++)
        sum += big[i].len;
    CHECK(sum == 3 * MIB && stats().split_allocs == 1);
    t_free(big, n);
    for (i = 0; i < 4; i++) {
        struct ps5wl_dmem_run p0 = sub(w[i], 0, GRAN), p1 = sub(w[i], 64 * GRAN, GRAN), p2 = sub(w[i], 127 * GRAN, GRAN);
        t_free(&p0, 1);
        t_free(&p1, 1);
        t_free(&p2, 1);
    }
    stats_consistent();
    down();
}

static void test_pa_mismatch(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_run r;
    unsigned n;

    fk_reset(L_SINGLE, 8, 8);
    F.wrong_pa_once = 1;                            /* window 0 comes back with a wrong pa, once */
    up(&c);
    CHECK(t_alloc(16 * KIB, 16 * KIB, 0, 3000, &r, 1, &n) == 0);
    CHECK(stats().pa_mismatch == 1);
    CHECK(fk_puts() >= 1 && F.first_put_set && F.first_put_off == 0);   /* put straight back */
    CHECK(fk_put_windows() >= 1);
    t_free(&r, 1);
    stats_consistent();
    down();
}

static void test_extents(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_run w[3], r[1];
    unsigned i, n;

    /* A|B are physically adjacent: the fake coalesces them into one run, the arena must still treat them as two extents */
    fk_reset(L_THREE, 12, 12);
    c.low_bytes = c.high_bytes = 22 * MIB;
    up(&c);
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &w[0], 1, &n) == 0);
    CHECK(fk_owned() == 12);
    CHECK(stats().pa_mismatch == 0 && stats().bad_runs == 0);
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &w[1], 1, &n) == 0);
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &w[2], 1, &n) == 0);
    for (i = 0; i < 4; i++) {                       /* each 4 MiB run must sit inside one extent */
        struct ps5wl_dmem_run q;
        CHECK(t_alloc(4 * MIB, 2 * MIB, 0, 2000, &q, 1, &n) == 0);
        CHECK(win_of(&q) >= 4);                     /* window 3 (A's last) cannot pair with B's first */
        r[0] = q;
        (void)r;
    }
    /* what is left: A's window 3 */
    {
        struct ps5wl_dmem_run last;
        CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &last, 1, &n) == 0);
        CHECK(win_of(&last) == 3);
    }
    down();

    /* discontiguous extents but a core that wrongly coalesces across the boundary: pa of the tail does not fit */
    fk_reset(L_TWO_DISC, 16, 16);
    F.coalesce_force = 1;
    F.nforce = 2;
    F.force_list[0] = 7;
    F.force_list[1] = 8;
    c = cfg0();
    up(&c);
    CHECK(t_alloc(16 * KIB, 16 * KIB, 0, 3000, &w[0], 1, &n) == 0);
    CHECK(win_of(&w[0]) == 7);
    CHECK(stats().pa_mismatch == 1);
    CHECK(fk_state(7) == ST_LENT && fk_state(8) == ST_BALLOONED);   /* the B part was put straight back */
    t_free(&w[0], 1);
    down();
}

static void test_trim_timing(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_run r[3];
    unsigned i, n;
    uint64_t t0;

    fk_reset(L_SINGLE, 8, 8);
    c.trim_ms = 300;
    up(&c);
    for (i = 0; i < 3; i++)
        CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &r[i], 1, &n) == 0);
    CHECK(fk_owned() == 3);
    t0 = mono_ns();
    for (i = 0; i < 3; i++)
        t_free(&r[i], 1);
    sleep_ms(120);
    CHECK(fk_puts() == 0 && fk_owned() == 3);       /* not before trim_ms */
    CHECK(WAIT_UNTIL(fk_owned() == 0, 3000));
    CHECK(ms_since(t0) >= 280);
    CHECK(stats().trim_windows == 3 && stats().lent_bytes == 0);
    down();
}

static void test_trim_reserve(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_run r[4];
    unsigned i, n;

    fk_reset(L_SINGLE, 8, 8);
    c.trim_ms = 80;
    c.reserve_bytes = 4 * MIB;
    up(&c);
    for (i = 0; i < 4; i++)
        CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &r[i], 1, &n) == 0);
    for (i = 0; i < 4; i++)
        t_free(&r[i], 1);
    CHECK(WAIT_UNTIL(fk_owned() == 2, 3000));
    sleep_ms(300);
    CHECK(fk_owned() == 2);                          /* the reserve stays */
    CHECK(fk_state(0) == ST_LENT && fk_state(1) == ST_LENT);   /* the oldest are kept, the newest went back */
    down();
}

static void test_trim_live(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_run r[4];
    unsigned i, n;

    fk_reset(L_SINGLE, 8, 8);
    c.trim_ms = 100;
    up(&c);
    for (i = 0; i < 4; i++)
        CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &r[i], 1, &n) == 0);
    for (i = 0; i < 3; i++)
        t_free(&r[i], 1);
    CHECK(WAIT_UNTIL(fk_owned() == 1, 3000));
    sleep_ms(300);
    CHECK(fk_owned() == 1 && fk_state(3) == ST_LENT);   /* the window with a live allocation never goes back */
    t_free(&r[3], 1);
    CHECK(WAIT_UNTIL(fk_owned() == 0, 3000));
    down();
}

static void test_reclaim(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_run r[6], pin;
    unsigned i, n, g0;

    fk_reset(L_SINGLE, 16, 16);
    c.reserve_bytes = 64 * MIB;                      /* a huge reserve and trim_ms: reclaim must ignore both */
    up(&c);
    for (i = 0; i < 6; i++)
        CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &r[i], 1, &n) == 0);
    for (i = 0; i < 6; i++)
        t_free(&r[i], 1);
    sleep_ms(80);
    CHECK(fk_owned() == 6);
    fk_lock();
    F.reclaim = 6 * MIB;
    fk_unlock();
    CHECK(WAIT_UNTIL(fk_owned() == 3, 2000));
    fk_lock();
    F.reclaim = 0;
    fk_unlock();
    sleep_ms(100);
    CHECK(fk_owned() == 3);
    CHECK(fk_state(0) == ST_LENT && fk_state(1) == ST_LENT && fk_state(2) == ST_LENT);   /* newest went back */
    CHECK(stats().reclaim_windows == 3 && stats().reclaim_requests >= 1);
    down();

    /* after a reclaim the speculative refill holds off (holdoff_ms) */
    fk_reset(L_SINGLE, 16, 16);
    c = cfg0();
    c.low_bytes = 4 * MIB;
    c.high_bytes = 8 * MIB;
    c.reserve_bytes = 64 * MIB;
    c.holdoff_ms = 500;
    up(&c);
    CHECK(t_alloc(16 * KIB, 16 * KIB, 0, 2000, &pin, 1, &n) == 0);    /* pins window 0 */
    CHECK(WAIT_UNTIL(fk_owned() >= 3, 2000));
    sleep_ms(100);
    fk_lock();
    F.reclaim = 100 * MIB;
    fk_unlock();
    CHECK(WAIT_UNTIL(fk_owned() == 1, 2000));        /* every wholly free window went back, the pinned one stays */
    fk_lock();
    F.reclaim = 0;
    fk_unlock();
    sleep_ms(30);
    g0 = fk_gets();
    sleep_ms(250);
    CHECK(fk_gets() == g0);                          /* idle < low, but no speculative refill during the holdoff */
    CHECK(WAIT_UNTIL(fk_gets() > g0, 3000));         /* ... and it resumes afterwards */
    t_free(&pin, 1);
    down();
}

static void test_revoke(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_run live, idle, x;
    unsigned n;

    fk_reset(L_SINGLE, 8, 8);
    up(&c);
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &live, 1, &n) == 0);      /* window 0 */
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &idle, 1, &n) == 0);      /* window 1 */
    t_free(&idle, 1);
    fk_revoke(0);
    fk_revoke(1);
    CHECK(WAIT_UNTIL(fk_state(1) == ST_GUEST, 2000));   /* idle revoked window: PUT now (REVOKING -> deflate done) */
    CHECK(WAIT_UNTIL(stats().revokes_blocked >= 1, 2000));
    sleep_ms(80);
    CHECK(fk_state(0) == ST_REVOKING);               /* live window: blocked, untouched */
    /* the arena keeps serving, and not out of the revoked window */
    CHECK(t_alloc(16 * KIB, 16 * KIB, 0, 2000, &x, 1, &n) == 0);
    CHECK(win_of(&x) != 0);
    t_free(&x, 1);
    t_free(&live, 1);
    CHECK(WAIT_UNTIL(fk_state(0) == ST_GUEST, 2000)); /* freed -> PUT promptly */
    stats_consistent();
    down();
}

static void test_epoch(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_run r[3], lv, x[1];
    unsigned i, n, p0;

    /* (a) the epoch shows in QUERY */
    fk_reset(L_SINGLE, 8, 8);
    up(&c);
    for (i = 0; i < 3; i++)
        CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &r[i], 1, &n) == 0);
    lv = r[2];
    t_free(&r[0], 1);
    t_free(&r[1], 1);
    fk_bump_epoch();
    CHECK(WAIT_UNTIL(stats().dead, 2000));
    CHECK(ps5wl_dmem_alloc(16 * KIB, 16 * KIB, 0, 100, x, 1, &n) == -ENODEV);
    CHECK(ps5wl_dmem_free(&lv, 1) == -ENODEV);
    shadow_clear(&lv);
    CHECK(fk_puts() == 0);                           /* dropped without a PUT */
    CHECK(__atomic_load_n(&epoch_cb_count, __ATOMIC_SEQ_CST) == 1);
    CHECK(stats().dropped_bytes == 6 * MIB && stats().lent_bytes == 0);
    down();
    CHECK(fk_puts() == 0);

    /* (b) the PUT answers -ENOENT */
    fk_reset(L_SINGLE, 8, 8);
    c = cfg0();
    c.trim_ms = 30;
    up(&c);
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &r[0], 1, &n) == 0);
    fk_lock();
    F.put_enoent = 1;
    fk_unlock();
    t_free(&r[0], 1);
    CHECK(WAIT_UNTIL(stats().dead, 2000));
    p0 = fk_puts();
    CHECK(fk_put_windows() == 0);
    sleep_ms(150);
    CHECK(fk_puts() == p0);                          /* no further PUT once halted */
    down();

    /* (c) a GET reply carries a new epoch */
    fk_reset(L_SINGLE, 8, 8);
    c = cfg0();
    F.epoch_on_get = 1;
    up(&c);
    CHECK(ps5wl_dmem_alloc(16 * KIB, 16 * KIB, 0, 2000, x, 1, &n) == -ENODEV);
    CHECK(stats().dead && fk_puts() == 0);
    down();
}

static void test_fallback(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_backend b = be_full();
    struct ps5wl_dmem_run r[4];
    unsigned n;
    int variant;

    for (variant = 0; variant < 3; variant++) {
        fk_reset(L_SINGLE, 8, 8);
        epoch_cb_count = 0;
        if (variant == 0) {                          /* no balloon backend at all */
            b = be_full();
            b.get = NULL;
            b.put = NULL;
            b.query = NULL;
            CHECK(ps5wl_dmem_init(&b, NULL, 0, &c) == 0);
        } else if (variant == 1) {                   /* the core has no balloon: QUERY -ENOSYS */
            F.enosys_query = 1;
            b = be_full();
            CHECK(ps5wl_dmem_init(&b, F.ext, F.next, &c) == 0);
        } else {                                     /* GET -ENOSYS while nothing is lent */
            F.enosys_get = 1;
            b = be_full();
            b.query = NULL;
            CHECK(ps5wl_dmem_init(&b, F.ext, F.next, &c) == 0);
        }
        CHECK(ps5wl_dmem_alloc(MIB, 64 * KIB, 0, 2000, r, 1, &n) == 0);
        CHECK(n == 1 && r[0].len == MIB && r[0].dmem % (64 * KIB) == 0);
        CHECK(stats().fallback == 1 && stats().fallback_sdk_bytes == MIB);
        CHECK(ps5wl_dmem_alloc(3 * MIB, 16 * KIB, PS5WL_DMEM_ALLOW_SPLIT, 0, &r[1], 4, &n) == 0 && n == 1);
        CHECK(ps5wl_dmem_free(&r[0], 1) == 0 && ps5wl_dmem_free(&r[1], 1) == 0);
        CHECK(F.sdk_allocs == 2 && F.sdk_frees == 2);
        CHECK(ps5wl_dmem_free(&r[0], 1) == -ENOENT);   /* the SDK refuses a double free: surfaced */
        CHECK(F.puts == 0 && F.live[0] == 0);
        if (variant == 0)
            CHECK(F.gets == 0);
        down();
    }
    /* sdk-less backend with the balloon absent cannot start */
    fk_reset(L_SINGLE, 8, 8);
    F.enosys_query = 1;
    b = be_full();
    b.sdk_alloc = NULL;
    CHECK(ps5wl_dmem_init(&b, F.ext, F.next, &c) == -ENOSYS);
    b.get = NULL;
    CHECK(ps5wl_dmem_init(&b, NULL, 0, &c) == -EINVAL);
}

static void test_timeouts(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_run r[4];
    unsigned n;
    uint64_t t0;

    /* (a) the guest cannot supply more: -ENOMEM after about timeout_ms, never forever */
    fk_reset(L_SINGLE, 4, 2);
    up(&c);
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &r[0], 1, &n) == 0);
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &r[1], 1, &n) == 0);
    t0 = mono_ns();
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 100, &r[2], 1, &n) == -ENOMEM);
    CHECK(ms_since(t0) >= 90 && ms_since(t0) < 800);
    CHECK(fk_gets() >= 3);
    /* (e) more than the whole table can never fit */
    t0 = mono_ns();
    CHECK(ps5wl_dmem_alloc(10 * MIB, 16 * KIB, 0, 5000, r, 1, &n) == -ENOMEM);
    CHECK(ms_since(t0) < 50);
    t_free(&r[0], 1);
    t_free(&r[1], 1);
    down();

    /* (b) timeout 0 never waits but kicks the refill */
    fk_reset(L_SINGLE, 4, 4);
    up(&c);
    t0 = mono_ns();
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 0, &r[0], 1, &n) == -ENOMEM);
    CHECK(ms_since(t0) < 50);
    CHECK(WAIT_UNTIL(fk_owned() >= 1, 2000));
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 0, &r[0], 1, &n) == 0);
    t_free(&r[0], 1);
    down();

    /* (c) a hard backend failure ends the wait early */
    fk_reset(L_SINGLE, 4, 4);
    F.hard_enomem = 1;
    up(&c);
    t0 = mono_ns();
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 4000, &r[0], 1, &n) == -ENOMEM);
    CHECK(ms_since(t0) < 1000);
    CHECK(stats().get_hard_failures >= 1);
    fk_lock();
    F.hard_enomem = 0;
    fk_unlock();
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &r[0], 1, &n) == 0);
    t_free(&r[0], 1);
    down();

    /* (d) EAGAIN is retried with a back-off inside the timeout */
    fk_reset(L_SINGLE, 4, 4);
    F.eagain = 3;
    up(&c);
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 3000, &r[0], 1, &n) == 0);
    CHECK(fk_gets() >= 4);
    t_free(&r[0], 1);
    down();
}

/* Mutant 1 target: the backend is blocked inside PUT; the windows being put must not be handed out, and
 * alloc must not wait on the backend. */
static void test_putting_state(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_run r[2], x;
    unsigned n;
    uint64_t t0;

    fk_reset(L_SINGLE, 8, 8);
    c.trim_ms = 30;
    up(&c);
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &r[0], 1, &n) == 0);
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &r[1], 1, &n) == 0);
    fk_lock();
    F.gate_on = 1;
    fk_unlock();
    t_free(&r[0], 1);
    t_free(&r[1], 1);
    CHECK(WAIT_UNTIL((fk_lock(), ({ int v = F.put_in_flight; fk_unlock(); v; })), 3000));
    t0 = mono_ns();
    CHECK(t_alloc(16 * KIB, 16 * KIB, 0, 150, &x, 1, &n) == -ENOMEM);   /* windows are PUTTING: no fit, bounded wait */
    CHECK(ms_since(t0) >= 140 && ms_since(t0) < 1000);
    CHECK(stats().windows_putting >= 1);
    fk_lock();
    F.gate_on = 0;
    fk_wake();
    fk_unlock();
    CHECK(t_alloc(16 * KIB, 16 * KIB, 0, 3000, &x, 1, &n) == 0);
    t_free(&x, 1);
    stats_consistent();
    down();
}

static void test_watermark(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_run r[3];
    unsigned n;
    struct ps5wl_dmem_stats s;

    fk_reset(L_SINGLE, 64, 32);
    fk_preballoon(16);
    c.low_bytes = 4 * MIB;
    c.high_bytes = 8 * MIB;
    c.reserve_bytes = 64 * MIB;
    c.get_flags = PS5WL_DMEM_GET_NO_RAISE;
    up(&c);
    CHECK(t_alloc(16 * KIB, 16 * KIB, 0, 2000, &r[0], 1, &n) == 0);     /* demand GET: bytes + low = 6 MiB */
    s = stats();
    CHECK(s.lent_bytes == 6 * MIB);
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 0, &r[1], 1, &n) == 0);          /* no wait: there is idle memory */
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 0, &r[2], 1, &n) == 0);
    /* idle fell under low: the arena refills ahead of demand, with the configured (NO_RAISE) flags */
    CHECK(WAIT_UNTIL(stats().lent_bytes > 6 * MIB && stats().idle_bytes >= 4 * MIB, 2000));
    CHECK((F.flags_seen & 3) == 3);
    t_free(&r[0], 1); t_free(&r[1], 1); t_free(&r[2], 1);
    down();
}

static void test_no_spin(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_run r;
    unsigned n;
    uint64_t p0, p1;

    fk_reset(L_SINGLE, 8, 8);
    c.query_busy_ms = 100;
    up(&c);
    sleep_ms(300);
    CHECK(stats().arena_passes <= 2);                /* nothing lent, nothing wanted: asleep */
    CHECK(fk_gets() == 0 && fk_puts() == 0);
    CHECK(t_alloc(16 * KIB, 16 * KIB, 0, 2000, &r, 1, &n) == 0);
    sleep_ms(50);
    p0 = stats().arena_passes;
    sleep_ms(500);
    p1 = stats().arena_passes;
    CHECK(p1 - p0 <= 12);                             /* lent: one QUERY per 100 ms, nothing else */
    t_free(&r, 1);
    down();
}

static void test_init_validation(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_backend b = be_full();
    struct ps5wl_dmem_ext e[3];

    fk_reset(L_SINGLE, 8, 8);
    e[0].phys = UINT64_C(0x100000000) + 4096; e[0].len = 4 * MIB;
    CHECK(ps5wl_dmem_init(&b, e, 1, &c) == -EINVAL);           /* phys not 2 MiB aligned */
    e[0].phys = UINT64_C(0x100000000); e[0].len = 3 * MIB;
    e[1].phys = UINT64_C(0x200000000); e[1].len = 4 * MIB;
    CHECK(ps5wl_dmem_init(&b, e, 2, &c) == -EINVAL);           /* a non-last extent breaks window alignment */
    e[0].len = 4 * MIB; e[1].phys = UINT64_C(0x100200000);
    CHECK(ps5wl_dmem_init(&b, e, 2, &c) == -EINVAL);           /* overlap */
    e[0].len = 0;
    CHECK(ps5wl_dmem_init(&b, e, 1, &c) == -EINVAL);           /* empty */
    CHECK(ps5wl_dmem_init(&b, NULL, 0, &c) == -EINVAL);
    CHECK(ps5wl_dmem_init(NULL, e, 1, &c) == -EINVAL);
    e[0].len = 4 * MIB + 16 * KIB; e[0].phys = UINT64_C(0x100000000);
    CHECK(ps5wl_dmem_init(&b, e, 1, &c) == 0);                 /* a partial tail window is simply not lendable */
    CHECK(ps5wl_dmem_init(&b, e, 1, &c) == -EBUSY);
    down();
    CHECK(ps5wl_dmem_alloc(16 * KIB, 16 * KIB, 0, 0, (struct ps5wl_dmem_run[1]){ {0, 0} }, 1, (unsigned[1]){ 0 }) == -ENODEV);
    CHECK(ps5wl_dmem_init(&b, e, 1, NULL) == 0);               /* defaults; and re-init after fini works */
    down();
}

static void test_fini_put(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct ps5wl_dmem_run r[2];
    unsigned n;

    fk_reset(L_SINGLE, 8, 8);
    up(&c);
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &r[0], 1, &n) == 0);
    CHECK(t_alloc(2 * MIB, 2 * MIB, 0, 2000, &r[1], 1, &n) == 0);
    t_free(&r[1], 1);
    down();
    CHECK(fk_state(1) == ST_BALLOONED);              /* free window went back */
    CHECK(fk_state(0) == ST_LENT);                   /* leaked live window is never PUT */
    CHECK(stats().leaked_at_fini == 2 * MIB);
    shadow_clear(&r[0]);
}

/* ---- concurrency ---------------------------------------------------------------------------------- */

struct worker {
    pthread_t t;
    uint64_t rng;
    uint64_t deadline;
    unsigned allocs, fails, frees;
};

static void *worker_main(void *p)
{
    struct worker *w = p;
    static const uint64_t sizes[] = { 16 * KIB, 32 * KIB, 48 * KIB, 64 * KIB, 128 * KIB, 256 * KIB, 512 * KIB, MIB,
                                      2 * MIB, 3 * MIB, 4 * MIB };
    struct { struct ps5wl_dmem_run r[4]; unsigned n; } live[20];
    unsigned nl = 0;

    while (mono_ns() < w->deadline) {
        if (nl < 20 && (nl == 0 || rnd(&w->rng) % 100 < 55)) {
            uint64_t bytes = sizes[rnd(&w->rng) % (sizeof(sizes) / sizeof(sizes[0]))];
            uint64_t align = GRAN << (rnd(&w->rng) % 8);
            unsigned flags = rnd(&w->rng) % 10 < 3 ? PS5WL_DMEM_ALLOW_SPLIT : 0;
            int rc = t_alloc(bytes, align, flags, 100, live[nl].r, 4, &live[nl].n);
            if (rc == 0) {
                nl++;
                w->allocs++;
            } else {
                CHECK(rc == -ENOMEM);
                w->fails++;
            }
        } else {
            unsigned k = rnd(&w->rng) % nl;
            t_free(live[k].r, live[k].n);
            live[k] = live[--nl];
            w->frees++;
        }
    }
    while (nl) {
        nl--;
        t_free(live[nl].r, live[nl].n);
        w->frees++;
    }
    return NULL;
}

static void *chaos_main(void *p)
{
    struct worker *w = p;
    while (mono_ns() < w->deadline) {
        unsigned r = rnd(&w->rng) % 10;
        sleep_ms(12);
        fk_lock();
        F.reclaim = r < 3 ? (uint64_t)(rnd(&w->rng) % 4 + 1) * 2 * MIB : 0;
        if (r >= 7) {
            unsigned wi = rnd(&w->rng) % F.nwin;
            if (F.st[wi] == ST_LENT)
                F.st[wi] = ST_REVOKING;
        }
        fk_unlock();
    }
    fk_lock();
    F.reclaim = 0;
    fk_unlock();
    return NULL;
}

static void test_concurrent(void)
{
    struct ps5wl_dmem_config c = cfg0();
    struct worker w[9];
    unsigned i, allocs = 0, fails = 0, frees = 0;
    uint64_t dl;

    fk_reset(L_SINGLE, 64, 48);
    c.low_bytes = 4 * MIB;
    c.high_bytes = 8 * MIB;
    c.reserve_bytes = 4 * MIB;
    c.trim_ms = 30;
    c.query_busy_ms = 10;
    c.query_wanted_ms = 10;
    c.retry_ms = 2;
    c.holdoff_ms = 20;
    up(&c);
    dl = mono_ns() + 1000u * 1000000u;
    for (i = 0; i < 9; i++) {
        memset(&w[i], 0, sizeof(w[i]));
        w[i].rng = UINT64_C(0x9E3779B97F4A7C15) * (i + 1);
        w[i].deadline = dl;
        pthread_create(&w[i].t, NULL, i < 8 ? worker_main : chaos_main, &w[i]);
    }
    for (i = 0; i < 9; i++)
        pthread_join(w[i].t, NULL);
    for (i = 0; i < 8; i++) {
        allocs += w[i].allocs;
        fails += w[i].fails;
        frees += w[i].frees;
    }
    CHECK(allocs == frees && allocs > 500);
    printf("  concurrent: %u allocs, %u timeouts, gets %u puts %u (%u windows)\n", allocs, fails, fk_gets(),
           fk_puts(), fk_put_windows());
    CHECK(WAIT_UNTIL(stat_used_is(0), 3000));
    CHECK(WAIT_UNTIL(fk_owned() <= 2 && fk_count(ST_REVOKING) == 0, 5000));
    CHECK(WAIT_UNTIL(stats().lent_bytes == (uint64_t)fk_owned() * WIN && stats().putting_bytes == 0, 3000));
    stats_consistent();
    CHECK(stats().bad_frees == 0 && stats().put_einval_dropped == 0 && stats().bad_runs == 0);
    down();
    CHECK(fk_owned() == 0);
}

/* ---- latency ---------------------------------------------------------------------------------------- */

static int cmp_u32v(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static void report(const char *what, uint32_t *v, unsigned n)
{
    if (!n)
        return;
    qsort(v, n, sizeof(v[0]), cmp_u32v);
    printf("    %-14s n=%-7u p50 %6u ns  p99 %6u ns  max %8u ns\n", what, n, v[n / 2], v[(unsigned)((uint64_t)n * 99 / 100)],
           v[n - 1]);
}

static void latency(unsigned nwin, uint64_t lend_bytes, unsigned iters)
{
    static const uint64_t cls[] = { 16 * KIB, 64 * KIB, 256 * KIB, MIB, 2 * MIB };
#define NCLS (sizeof(cls) / sizeof(cls[0]))
    struct ps5wl_dmem_config c = cfg0();
    struct { struct ps5wl_dmem_run r; int cls; int live; } ring[32];
    uint32_t *la[NCLS], *lf[NCLS];
    unsigned na[NCLS] = { 0 }, nf[NCLS] = { 0 }, i, n, fails = 0;
    uint64_t rng = 0x1234567;

    for (i = 0; i < NCLS; i++) {
        la[i] = malloc(sizeof(uint32_t) * iters);
        lf[i] = malloc(sizeof(uint32_t) * iters);
    }
    memset(ring, 0, sizeof(ring));
    fk_reset(L_SINGLE, nwin, nwin);
    c.low_bytes = c.high_bytes = c.reserve_bytes = lend_bytes;
    up(&c);
    {
        struct ps5wl_dmem_run warm;
        CHECK(ps5wl_dmem_alloc(16 * KIB, 16 * KIB, 0, 5000, &warm, 1, &n) == 0);
        CHECK(WAIT_UNTIL(stats().lent_bytes >= lend_bytes, 20000));
        CHECK(ps5wl_dmem_free(&warm, 1) == 0);
    }
    for (i = 0; i < iters; i++) {
        unsigned s = rnd(&rng) % 32;
        uint64_t t0, t1;
        if (ring[s].live) {
            t0 = mono_ns();
            CHECK(ps5wl_dmem_free(&ring[s].r, 1) == 0);
            t1 = mono_ns();
            lf[ring[s].cls][nf[ring[s].cls]++] = (uint32_t)(t1 - t0);
            ring[s].live = 0;
        } else {
            int k = (int)(rnd(&rng) % NCLS);
            unsigned nr;
            t0 = mono_ns();
            int rc = ps5wl_dmem_alloc(cls[k], 16 * KIB, 0, 0, &ring[s].r, 1, &nr);
            t1 = mono_ns();
            if (rc) {
                fails++;
                continue;
            }
            la[k][na[k]++] = (uint32_t)(t1 - t0);
            ring[s].cls = k;
            ring[s].live = 1;
        }
    }
    printf("  latency: %u windows table, %llu MiB lent, %u ops (%u alloc misses)\n", nwin,
           (unsigned long long)(stats().lent_bytes / MIB), iters, fails);
    for (i = 0; i < NCLS; i++) {
        char nm[32];
        snprintf(nm, sizeof(nm), "alloc %lluK", (unsigned long long)(cls[i] / KIB));
        report(nm, la[i], na[i]);
    }
    for (i = 0; i < NCLS; i++) {
        char nm[32];
        snprintf(nm, sizeof(nm), "free  %lluK", (unsigned long long)(cls[i] / KIB));
        report(nm, lf[i], nf[i]);
    }
    for (i = 0; i < 32; i++)
        if (ring[i].live)
            CHECK(ps5wl_dmem_free(&ring[i].r, 1) == 0);
    down();
    for (i = 0; i < NCLS; i++) {
        free(la[i]);
        free(lf[i]);
    }
#undef NCLS
}

#define RUN(t) do {                                                                          \
    uint64_t _t0 = mono_ns();                                                                \
    t();                                                                                     \
    printf("ok   %-24s %5llu ms\n", #t, (unsigned long long)ms_since(_t0));                  \
    fflush(stdout);                                                                          \
} while (0)

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "latency")) {
        latency(64, 32 * MIB, 400000);
        latency(6144, 1024 * MIB, 400000);
        return 0;
    }
    RUN(test_basic);
    RUN(test_beyond_initial);
    RUN(test_oldest_first);
    RUN(test_bestfit_align);
    RUN(test_coalesce);
    RUN(test_multiwindow);
    RUN(test_split);
    RUN(test_pa_mismatch);
    RUN(test_extents);
    RUN(test_trim_timing);
    RUN(test_trim_reserve);
    RUN(test_trim_live);
    RUN(test_reclaim);
    RUN(test_revoke);
    RUN(test_epoch);
    RUN(test_fallback);
    RUN(test_timeouts);
    RUN(test_putting_state);
    RUN(test_watermark);
    RUN(test_no_spin);
    RUN(test_init_validation);
    RUN(test_fini_put);
    RUN(test_concurrent);
    latency(64, 32 * MIB, 30000);
    printf("PASS ps5wl-dmem\n");
    return 0;
}
