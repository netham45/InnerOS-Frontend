/* Host heap accounting by owner; see ps5wl_heap_account.h. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* dladdr, Dl_info */
#endif
#include "ps5wl_heap_account.h"

#include "pf.h"
#include "ps5log.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef PS5WL_PS5
#include <dlfcn.h>
#endif

enum {
#define PF_KIND(name, value, fields) name = value,
#include "pf_kinds_heap.h"
#undef PF_KIND
};

#define MAX_THREAD_ROWS 512u
#define MAX_OWNERS 96u
#define MAX_MODULE_ROWS 72u
#define SITE_ROWS 12u
#define EMIT_THREADS 48u
#define EMIT_OWNERS 48u
#define NAME_PERIOD_NS (30 * UINT64_C(1000000000))
#define PEAK_SLOTS 256u

/* Sony libc's heap totals (session_ps5.c has the layout): the allocator's own in-use figure next to the census's, so a gap shows what the hooks do not see. */
#ifdef PS5WL_PS5
extern int malloc_stats_fast(void *) __attribute__((weak));
struct libc_heap { uint16_t size, version; uint32_t reserved; size_t max_system, current_system, max_inuse, current_inuse; };
static uint64_t libc_inuse(void)
{
    struct libc_heap heap = { .size = sizeof(heap), .version = 1 };
    return malloc_stats_fast && malloc_stats_fast(&heap) == 0 ? (uint64_t)heap.current_inuse : 0;
}
#else
static uint64_t libc_inuse(void) { return 0; }
#endif

struct owner_sum {
    unsigned owner;
    uint64_t live, alloc_n, peak;
    unsigned threads;
};

struct snapshot {
    struct ps5wl_census_totals totals;
    uint64_t libc_inuse;
    struct ps5wl_census_thread_row th[MAX_THREAD_ROWS];
    unsigned nth;
    struct owner_sum ow[MAX_OWNERS];
    unsigned now;
    struct ps5wl_census_module_row mod[MAX_MODULE_ROWS];
    unsigned nmod;
    struct ps5wl_census_site_row site[SITE_ROWS];
    unsigned nsite;
};

static struct snapshot snap;                    /* one reader at a time: `busy` */
static atomic_flag busy = ATOMIC_FLAG_INIT;
static struct { unsigned owner_plus1; uint64_t peak; } peaks[PEAK_SLOTS];   /* peak of an owner's sum, seen at samples (reader only) */
static uint64_t last_tick_ns, last_name_ns;

/* sum the thread rows by owner; keeps the peak per owner */
static void sum_owners(struct snapshot *s)
{
    s->now = 0;
    for (unsigned i = 0; i < s->nth; ++i) {
        const struct ps5wl_census_thread_row *t = &s->th[i];
        unsigned k = 0;
        while (k < s->now && s->ow[k].owner != t->owner) ++k;
        if (k == s->now) {
            if (s->now == MAX_OWNERS) continue;      /* more owners than rows: the rest is in the process total only */
            s->ow[s->now++] = (struct owner_sum){ .owner = t->owner };
        }
        s->ow[k].live += t->live;
        s->ow[k].alloc_n += t->alloc_n;
        s->ow[k].threads++;
    }
    for (unsigned k = 0; k < s->now; ++k) {
        unsigned h = (s->ow[k].owner * 2654435761u) % PEAK_SLOTS, n = 0;
        while (n < PEAK_SLOTS && peaks[h].owner_plus1 && peaks[h].owner_plus1 != s->ow[k].owner + 1u) { h = (h + 1u) % PEAK_SLOTS; ++n; }
        if (n == PEAK_SLOTS) { s->ow[k].peak = s->ow[k].live; continue; }
        peaks[h].owner_plus1 = s->ow[k].owner + 1u;
        if (s->ow[k].live > peaks[h].peak) peaks[h].peak = s->ow[k].live;
        s->ow[k].peak = peaks[h].peak;
    }
}

/* with_libc: ask Sony libc for its in-use total.  Only samplers that may wait (the hcpu thread, the diagnostics worker) pass it: the watchdog-thread readers
 * (beacon, stall dumps) never touch the allocator, which may be what is stuck. */
static void take(struct snapshot *s, int with_libc)
{
    ps5wl_census_totals(&s->totals);
    s->libc_inuse = with_libc ? libc_inuse() : 0;
    s->nth = ps5wl_census_threads(s->th, MAX_THREAD_ROWS);
    s->nmod = ps5wl_census_modules_live(s->mod, MAX_MODULE_ROWS);
    s->nsite = ps5wl_census_top_sites(s->site, SITE_ROWS);
    sum_owners(s);
}

static int by_live_owner(const void *a, const void *b)
{
    const struct owner_sum *x = a, *y = b;
    return (x->live < y->live) - (x->live > y->live);
}

static int by_live_thread(const void *a, const void *b)
{
    const struct ps5wl_census_thread_row *x = a, *y = b;
    return (x->live < y->live) - (x->live > y->live);
}

/* ---- pf ---- */

static void pack_name(const char *name, uint64_t *a, uint64_t *b)
{
    const char *base = strrchr(name, '/');
    base = base ? base + 1 : name;
    if (!strncmp(base, "lib", 3)) base += 3;
    char buf[16] = {0};
    for (unsigned i = 0; i < sizeof(buf) && base[i] && !(base[i] == '.' && base[i + 1] == 's' && base[i + 2] == 'o'); ++i) buf[i] = base[i];
    memcpy(a, buf, 8);
    memcpy(b, buf + 8, 8);
}

static uint64_t mod_off(uint32_t mod, uint64_t off)
{
    return ((uint64_t)(mod & 0xffffu) << 48) | (off & ((UINT64_C(1) << 48) - 1u));
}

void ps5wl_heap_account_tick(uint64_t now_ns)
{
    if (!now_ns || (last_tick_ns && now_ns - last_tick_ns < PS5WL_HEAP_PERIOD_NS)) return;
    if (atomic_flag_test_and_set_explicit(&busy, memory_order_acquire)) return;
    last_tick_ns = now_ns;
    struct snapshot *s = &snap;
    take(s, 1);
    const uint64_t t = now_ns;
    ps5pf_rec_comp(HEAP_TOTAL, 0, t, t, s->totals.live_bytes, s->totals.live_peak, s->libc_inuse);
    ps5pf_rec_comp(HEAP_DROPS, 0, t, t, (s->totals.missed_lock & 0xffffffffu) | (s->totals.table_full << 32),
                   (s->totals.unmatched_free & 0xffffffffu) | (s->totals.site_full << 32),
                   (s->totals.thread_slots_used & 0xffffffffu) | (s->totals.thread_slots_full << 32));
    const int names = !last_name_ns || now_ns - last_name_ns >= NAME_PERIOD_NS;
    if (names) last_name_ns = now_ns;
    for (unsigned i = 0; i < s->nmod; ++i) {
        if (!s->mod[i].live_bytes && !s->mod[i].alloc_n) continue;
        ps5pf_rec_comp(HEAP_MODULE, i, t, t, s->mod[i].live_bytes, s->mod[i].live_n, s->mod[i].alloc_n);
        if (names) {
            uint64_t a, b;
            pack_name(s->mod[i].name, &a, &b);
            ps5pf_rec_comp(HEAP_NAME, i, t, t, a, b, 0);
        }
    }
    qsort(s->ow, s->now, sizeof(s->ow[0]), by_live_owner);
    for (unsigned i = 0; i < s->now && i < EMIT_OWNERS; ++i)
        ps5pf_rec_comp(HEAP_OWNER, s->ow[i].owner, t, t, s->ow[i].live, s->ow[i].peak,
                       (uint64_t)s->ow[i].threads | (s->ow[i].alloc_n << 32));
    qsort(s->th, s->nth, sizeof(s->th[0]), by_live_thread);
    for (unsigned i = 0; i < s->nth && i < EMIT_THREADS; ++i) {
        const struct ps5wl_census_thread_row *r = &s->th[i];
        ps5pf_rec_comp(HEAP_THREAD, r->slot, t, t, r->live, r->peak, (uint64_t)r->owner | ((uint64_t)r->role << 32));
        ps5pf_rec_comp(HEAP_THREAD_FLOW, r->slot, t, t, r->alloc_n, r->alloc_bytes, r->xfree_bytes);
    }
    for (unsigned i = 0; i < s->nsite; ++i)
        ps5pf_rec_comp(HEAP_SITE, i + 1u, t, t, mod_off(s->site[i].mod0, s->site[i].off0), mod_off(s->site[i].mod1, s->site[i].off1), s->site[i].live_bytes);
    atomic_flag_clear_explicit(&busy, memory_order_release);
}

/* ---- text ---- */

/* A site's pc as module+offset.  The census table holds the modules the loader lists; the Mesa DSOs the root loader maps are not in it (their sites came out as "?+0x205...": the
 * raw pc), but dladdr finds them, as the Venus PC sampler's does, so an unresolved pc is asked of dladdr. */
static void pc_text(const struct snapshot *s, uint32_t mod, uint64_t off, char *out, size_t n)
{
    if (mod < s->nmod) {
        snprintf(out, n, "%s+0x%llx", s->mod[mod].name, (unsigned long long)off);
        return;
    }
#ifdef PS5WL_PS5
    Dl_info info;
    if (off && dladdr((const void *)(uintptr_t)off, &info) && info.dli_fname && info.dli_fbase) {
        const char *base = strrchr(info.dli_fname, '/');
        snprintf(out, n, "%.48s+0x%llx", base ? base + 1 : info.dli_fname, (unsigned long long)(off - (uint64_t)(uintptr_t)info.dli_fbase));
        return;
    }
#endif
    snprintf(out, n, "?+0x%llx", (unsigned long long)off);
}

static unsigned text_locked(struct snapshot *s, ps5wl_census_emit_fn emit, void *ctx, unsigned level)
{
    char line[400];
    unsigned lines = 0;
    snprintf(line, sizeof(line),
             "heap: live=%llu peak=%llu blocks=%llu libc_inuse=%llu threads=%llu/%u missed_lock=%llu table_full=%llu unmatched_free=%llu site_full=%llu",
             (unsigned long long)s->totals.live_bytes, (unsigned long long)s->totals.live_peak, (unsigned long long)s->totals.live_n,
             (unsigned long long)s->libc_inuse, (unsigned long long)s->totals.thread_slots_used, 512u,
             (unsigned long long)s->totals.missed_lock, (unsigned long long)s->totals.table_full, (unsigned long long)s->totals.unmatched_free,
             (unsigned long long)s->totals.site_full);
    emit(ctx, line); ++lines;
    qsort(s->ow, s->now, sizeof(s->ow[0]), by_live_owner);
    for (unsigned i = 0; i < s->now && i < ((level & 1u) ? 16u : 8u); ++i) {
        snprintf(line, sizeof(line), "heap-owner: ctx=%u live=%llu peak=%llu threads=%u allocs=%llu", s->ow[i].owner,
                 (unsigned long long)s->ow[i].live, (unsigned long long)s->ow[i].peak, s->ow[i].threads, (unsigned long long)s->ow[i].alloc_n);
        emit(ctx, line); ++lines;
    }
    for (unsigned i = 0; i < s->nmod; ++i) {
        if (!s->mod[i].live_bytes) continue;
        snprintf(line, sizeof(line), "heap-module: %s live=%llu blocks=%llu allocs=%llu", s->mod[i].name,
                 (unsigned long long)s->mod[i].live_bytes, (unsigned long long)s->mod[i].live_n, (unsigned long long)s->mod[i].alloc_n);
        emit(ctx, line); ++lines;
    }
    if (level & 1u) {
        qsort(s->th, s->nth, sizeof(s->th[0]), by_live_thread);
        for (unsigned i = 0; i < s->nth && i < 24u; ++i) {
            const struct ps5wl_census_thread_row *r = &s->th[i];
            snprintf(line, sizeof(line), "heap-thread: slot=%u owner=%u role=%u live=%llu peak=%llu allocs=%llu xfree=%llu dead=%u", r->slot, r->owner, r->role,
                     (unsigned long long)r->live, (unsigned long long)r->peak, (unsigned long long)r->alloc_n, (unsigned long long)r->xfree_bytes, r->dead ? 1u : 0u);
            emit(ctx, line); ++lines;
        }
        for (unsigned i = 0; i < s->nsite; ++i) {
            char pc0[96], pc1[96];
            pc_text(s, s->site[i].mod0, s->site[i].off0, pc0, sizeof(pc0));
            pc_text(s, s->site[i].mod1, s->site[i].off1, pc1, sizeof(pc1));
            snprintf(line, sizeof(line), "heap-site: rank=%u pc0=%s pc1=%s live=%llu blocks=%llu", i + 1u, pc0, pc1,
                     (unsigned long long)s->site[i].live_bytes, (unsigned long long)s->site[i].live_n);
            emit(ctx, line); ++lines;
        }
    }
    return lines;
}

unsigned ps5wl_heap_account_text(ps5wl_census_emit_fn emit, void *ctx, unsigned level)
{
    if (atomic_flag_test_and_set_explicit(&busy, memory_order_acquire)) return 0;
    take(&snap, (level & 2u) != 0);
    const unsigned lines = text_locked(&snap, emit, ctx, level);
    atomic_flag_clear_explicit(&busy, memory_order_release);
    return lines;
}

static void stall_emit(void *ctx, const char *line)
{
    ps5log("heap-stall %s %s", (const char *)ctx, line);
}

void ps5wl_heap_account_stall(const char *why)
{
    (void)ps5wl_heap_account_text(stall_emit, (void *)(why ? why : "?"), 1);
}

size_t ps5wl_heap_account_summary(char *buf, size_t cap)
{
    if (!cap || atomic_flag_test_and_set_explicit(&busy, memory_order_acquire)) return 0;
    struct snapshot *s = &snap;
    take(s, 0);
    qsort(s->ow, s->now, sizeof(s->ow[0]), by_live_owner);
    const int n = snprintf(buf, cap, "heap live=%llu peak=%llu top_ctx=%u top_live=%llu owners=%u drops=%llu",
                           (unsigned long long)s->totals.live_bytes, (unsigned long long)s->totals.live_peak,
                           s->now ? s->ow[0].owner : 0u, (unsigned long long)(s->now ? s->ow[0].live : 0), s->now,
                           (unsigned long long)(s->totals.missed_lock + s->totals.table_full + s->totals.site_full));
    atomic_flag_clear_explicit(&busy, memory_order_release);
    return n < 0 ? 0 : (size_t)n < cap ? (size_t)n : cap - 1;
}

void ps5wl_heap_account_reset(void)
{
    memset(peaks, 0, sizeof(peaks));
    last_tick_ns = last_name_ns = 0;
}
