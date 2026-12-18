/* Host test of the heap ledger (ps5wl_census.c thread/owner/module readers) and its pf/log readers (ps5wl_heap_account.c): exact byte counts per thread,
 * owner and module, cross-thread frees released from the allocating thread, owner inheritance, peaks, the pf record set and the text lines, and the hook cost.
 *   cc -std=gnu11 -O1 -Wall -Wextra -Werror -pthread -DPS5WL_PF=1 -I common/census -I common/ps5log -o heap-account \
 *      common/census/test/heap-account.c common/census/ps5wl_census.c common/census/ps5wl_heap_account.c && ./heap-account */
#define _GNU_SOURCE
#include "ps5wl_census.h"
#include "ps5wl_heap_account.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* the pf and log sinks the reader writes to */
struct rec { uint32_t kind, tid; uint64_t t0, t1, a, b, c; };
static struct rec recs[512];
static unsigned nrecs;
void ps5pf_rec_comp(uint32_t kind, uint32_t tid, uint64_t t0, uint64_t t1, uint64_t a, uint64_t b, uint64_t c)
{
    if (nrecs < sizeof(recs) / sizeof(recs[0])) recs[nrecs++] = (struct rec){ kind, tid, t0, t1, a, b, c };
}
static char logged[64][400];
static unsigned nlogged;
void ps5log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (nlogged < 64) vsnprintf(logged[nlogged++], sizeof(logged[0]), fmt, ap);
    va_end(ap);
}

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL %s:%d %s: ", __FILE__, __LINE__, #cond); printf(__VA_ARGS__); printf("\n"); } } while (0)

enum { HEAP_TOTAL = 0x140b, HEAP_DROPS, HEAP_MODULE, HEAP_NAME, HEAP_THREAD, HEAP_THREAD_FLOW, HEAP_OWNER, HEAP_SITE };

static char lines[64][400];
static unsigned nlines;
static void emit(void *ctx, const char *l) { (void)ctx; if (nlines < 64) snprintf(lines[nlines++], sizeof(lines[0]), "%s", l); }
static const char *find(const char *needle)
{
    for (unsigned i = 0; i < nlines; ++i) if (strstr(lines[i], needle)) return lines[i];
    return NULL;
}
static const struct rec *find_rec(uint32_t kind, uint32_t tid)
{
    for (unsigned i = 0; i < nrecs; ++i) if (recs[i].kind == kind && recs[i].tid == tid) return &recs[i];
    return NULL;
}

/* fake addresses: the census never dereferences a block */
static char arena[1 << 20];
static const uintptr_t pcs_vulkan[3] = { 0x20100, 0x1100, 0x1200 };    /* pc0 in libvulkan.so.1, pc1 in the executable */
static const uintptr_t pcs_exe[3] = { 0x1500, 0x1600, 0x1700 };

struct worker {
    unsigned owner, role, first, count, size;
    const uintptr_t *pcs;
    pthread_t child;
    unsigned child_owner_seen;
    pthread_barrier_t *done, *go;
};
static void *child_main(void *arg)
{
    struct worker *w = arg;
    ps5wl_census_thread_set(w->owner, 0);          /* what ps5wl_thread_create's pooled_main does with the creator's owner */
    ps5wl_census_alloc(arena + (size_t)(900000 + w->first) * 1u, 1000, pcs_exe);   /* the child holds one block of its own */
    return NULL;
}
static void *worker_main(void *arg)
{
    struct worker *w = arg;
    ps5wl_census_thread_set(w->owner, w->role);
    for (unsigned i = 0; i < w->count; ++i) ps5wl_census_alloc(arena + (size_t)(w->first + i) * 64, w->size, w->pcs);
    /* a thread this one starts inherits its owner */
    struct worker kid = { .owner = ps5wl_census_thread_owner(), .first = w->first };
    pthread_create(&w->child, NULL, child_main, &kid);
    pthread_join(w->child, NULL);
    pthread_barrier_wait(w->done);
    pthread_barrier_wait(w->go);                    /* stay alive: the slot is keyed by the thread */
    return NULL;
}

static void test_ledger(void)
{
    ps5wl_census_reset();
    ps5wl_heap_account_reset();
    ps5wl_census_module("ps5wl", 0x1000, 0x10000);
    ps5wl_census_module("/lib/libvulkan.so.1", 0x20000, 0x30000);
    {   /* the fatal handler's lookup: module name and offset, [base, end), nothing for a pc outside every module */
        const char *name = NULL; uintptr_t off = 0;
        if (!ps5wl_census_pc_module(0x20000 + 0x1234, &name, &off) || strcmp(name, "/lib/libvulkan.so.1") || off != 0x1234) { fprintf(stderr, "FAIL pc_module vulkan\n"); exit(1); }
        if (!ps5wl_census_pc_module(0x1000, &name, &off) || strcmp(name, "ps5wl") || off != 0) { fprintf(stderr, "FAIL pc_module exe base\n"); exit(1); }
        if (ps5wl_census_pc_module(0x30000, &name, &off) || ps5wl_census_pc_module(0x500, &name, &off)) { fprintf(stderr, "FAIL pc_module outside\n"); exit(1); }
    }
    pthread_barrier_t done, go;
    pthread_barrier_init(&done, NULL, 3);
    pthread_barrier_init(&go, NULL, 3);
    struct worker a = { .owner = 7, .role = 6, .first = 0, .count = 100, .size = 1000, .pcs = pcs_vulkan, .done = &done, .go = &go };
    struct worker b = { .owner = 9, .role = 8, .first = 1000, .count = 50, .size = 4000, .pcs = pcs_exe, .done = &done, .go = &go };
    pthread_t ta, tb;
    pthread_create(&ta, NULL, worker_main, &a);
    pthread_create(&tb, NULL, worker_main, &b);
    pthread_barrier_wait(&done);

    /* the main thread frees ten of A's blocks: they leave A's ledger, and are counted as cross-thread frees */
    for (unsigned i = 0; i < 10; ++i) ps5wl_census_free(arena + (size_t)i * 64);

    struct ps5wl_census_thread_row rows[16];
    const unsigned n = ps5wl_census_threads(rows, 16);
    unsigned found_a = 0, found_b = 0;
    for (unsigned i = 0; i < n; ++i) {
        if (rows[i].owner == 7 && rows[i].alloc_n == 100) {
            found_a++;
            CHECK(rows[i].live == 90000 && rows[i].peak == 100000 && rows[i].role == 6 && rows[i].free_n == 10 && rows[i].xfree_bytes == 10000,
                  "A live=%llu peak=%llu free_n=%llu xfree=%llu", (unsigned long long)rows[i].live, (unsigned long long)rows[i].peak,
                  (unsigned long long)rows[i].free_n, (unsigned long long)rows[i].xfree_bytes);
        }
        if (rows[i].owner == 9 && rows[i].alloc_n == 50) {
            found_b++;
            CHECK(rows[i].live == 200000 && rows[i].peak == 200000 && rows[i].xfree_bytes == 0, "B live=%llu", (unsigned long long)rows[i].live);
        }
    }
    CHECK(found_a == 1 && found_b == 1 && n == 4, "rows a=%u b=%u of %u", found_a, found_b, n);

    struct ps5wl_census_totals t;
    ps5wl_census_totals(&t);
    CHECK(t.live_bytes == 292000 && t.live_peak == 302000 && t.thread_slots_used >= 5, "totals live=%llu peak=%llu slots=%llu",
          (unsigned long long)t.live_bytes, (unsigned long long)t.live_peak, (unsigned long long)t.thread_slots_used);

    struct ps5wl_census_module_row mods[8];
    const unsigned nm = ps5wl_census_modules_live(mods, 8);
    CHECK(nm == 3 && !strcmp(mods[0].name, "ps5wl") && mods[0].live_bytes == 202000 && mods[1].live_bytes == 90000 && mods[2].live_bytes == 0 &&
          !strcmp(mods[2].name, "other"), "modules n=%u exe=%llu vk=%llu", nm, (unsigned long long)mods[0].live_bytes, (unsigned long long)mods[1].live_bytes);

    struct ps5wl_census_site_row sites[4];
    const unsigned ns = ps5wl_census_top_sites(sites, 4);
    CHECK(ns == 2 && sites[0].live_bytes == 202000 && sites[0].mod0 == 0 && sites[0].off0 == 0x500 && sites[1].live_bytes == 90000 &&
          sites[1].mod0 == 1 && sites[1].off0 == 0x100 && sites[1].mod1 == 0 && sites[1].off1 == 0x100, "top sites n=%u", ns);

    /* pf records */
    nrecs = 0;
    ps5wl_heap_account_tick(5 * UINT64_C(1000000000));
    const struct rec *r = find_rec(HEAP_TOTAL, 0);
    CHECK(r && r->t0 == 5000000000u && r->a == 292000 && r->b == 302000 && r->c == 0, "HEAP_TOTAL");
    r = find_rec(HEAP_OWNER, 7);
    CHECK(r && r->a == 91000 && r->b == 91000 && (r->c & 0xffffffffu) == 2 && (r->c >> 32) == 101, "HEAP_OWNER 7 a=%llu thr=%llu allocs=%llu",
          r ? (unsigned long long)r->a : 0, r ? (unsigned long long)(r->c & 0xffffffffu) : 0, r ? (unsigned long long)(r->c >> 32) : 0);
    r = find_rec(HEAP_OWNER, 9);
    CHECK(r && r->a == 201000 && (r->c & 0xffffffffu) == 2, "HEAP_OWNER 9 (the thread it started inherits the owner)");
    r = find_rec(HEAP_MODULE, 1);
    CHECK(r && r->a == 90000 && r->b == 90 && r->c == 100, "HEAP_MODULE vulkan");
    r = find_rec(HEAP_NAME, 1);
    CHECK(r && !memcmp(&r->a, "vulkan\0\0", 8) && r->b == 0, "HEAP_NAME stripped lib/.so*");
    CHECK(find_rec(HEAP_DROPS, 0) != NULL, "HEAP_DROPS");
    unsigned thread_recs = 0;
    for (unsigned i = 0; i < nrecs; ++i) if (recs[i].kind == HEAP_THREAD && ((recs[i].c & 0xffffffffu) == 7 || (recs[i].c & 0xffffffffu) == 9)) thread_recs++;
    CHECK(thread_recs >= 2, "HEAP_THREAD rows %u", thread_recs);
    r = find_rec(HEAP_SITE, 1);
    CHECK(r && r->c == 202000 && (r->a >> 48) == 0 && (r->a & 0xffffffffffffull) == 0x500, "HEAP_SITE rank 1");
    const unsigned before = nrecs;
    ps5wl_heap_account_tick(5 * UINT64_C(1000000000) + 1000000000);   /* inside the period: nothing */
    CHECK(nrecs == before, "tick inside the period emitted");
    ps5wl_heap_account_tick(7 * UINT64_C(1000000000) + 1);
    CHECK(nrecs > before, "tick after the period emitted nothing");

    /* text */
    nlines = 0;
    const unsigned tl = ps5wl_heap_account_text(emit, NULL, 1);
    CHECK(tl == nlines && find("heap: live=292000 peak=302000") && find("heap-owner: ctx=9 live=201000 peak=201000 threads=2") &&
          find("heap-owner: ctx=7 live=91000") && find("heap-module: ps5wl live=202000") && find("heap-module: /lib/libvulkan.so.1 live=90000") &&
          find("heap-thread:") && find("heap-site: rank=1 pc0=ps5wl+0x500"), "text lines=%u", tl);
    nlogged = 0;
    ps5wl_heap_account_stall("virgl_lock 5s");
    CHECK(nlogged > 5 && strstr(logged[0], "heap-stall virgl_lock 5s heap: live=292000") != NULL, "stall lines=%u", nlogged);

    /* the rest of A's blocks go: live returns to 0 for A, the owner peak stays */
    pthread_barrier_wait(&go);
    pthread_join(ta, NULL);
    pthread_join(tb, NULL);
    for (unsigned i = 10; i < 100; ++i) ps5wl_census_free(arena + (size_t)i * 64);
    ps5wl_census_totals(&t);
    CHECK(t.live_bytes == 202000 && t.live_peak == 302000, "after frees live=%llu", (unsigned long long)t.live_bytes);
    nrecs = 0;
    ps5wl_heap_account_tick(100 * UINT64_C(1000000000));
    r = find_rec(HEAP_OWNER, 7);
    CHECK(r && r->a == 1000 && r->b == 91000, "owner 7 live 1000 (the child's block) peak kept: a=%llu b=%llu", r ? (unsigned long long)r->a : 1, r ? (unsigned long long)r->b : 1);
}

/* concurrent stress: the ledger must agree with the census totals, never go negative */
#define STRESS_THREADS 8u
#define STRESS_BLOCKS 4096u
static void *stress_main(void *arg)
{
    const unsigned me = (unsigned)(uintptr_t)arg;
    ps5wl_census_thread_set(100 + me, 0);
    uint32_t seed = me * 7919u + 1u;
    for (unsigned round = 0; round < 6; ++round) {
        for (unsigned i = 0; i < STRESS_BLOCKS; ++i) {
            const uintptr_t pcs[3] = { 0x1000 + (i & 7u) * 16u, 0x2000, 0x3000 };
            ps5wl_census_alloc(arena + ((size_t)me * STRESS_BLOCKS + i) * 8u, 24u + (seed = seed * 1664525u + 1013904223u) % 500u, pcs);
        }
        for (unsigned i = 0; i < STRESS_BLOCKS; i += 2) ps5wl_census_free(arena + ((size_t)me * STRESS_BLOCKS + i) * 8u);
        for (unsigned i = 1; i < STRESS_BLOCKS; i += 2) ps5wl_census_free(arena + ((size_t)me * STRESS_BLOCKS + i) * 8u);
    }
    return NULL;
}

static void test_stress(void)
{
    ps5wl_census_reset();
    pthread_t th[STRESS_THREADS];
    for (uintptr_t i = 0; i < STRESS_THREADS; ++i) pthread_create(&th[i], NULL, stress_main, (void *)i);
    for (unsigned i = 0; i < STRESS_THREADS; ++i) pthread_join(th[i], NULL);
    struct ps5wl_census_totals t;
    ps5wl_census_totals(&t);
    struct ps5wl_census_thread_row rows[32];
    const unsigned n = ps5wl_census_threads(rows, 32);
    uint64_t live = 0, allocs = 0;
    for (unsigned i = 0; i < n; ++i) { live += rows[i].live; allocs += rows[i].alloc_n; }
    /* a shard lock that stays busy drops the event (counted): the figures then undercount by the drops, and the ledger and the census still agree */
    const uint64_t total = (uint64_t)STRESS_THREADS * STRESS_BLOCKS * 6u;
    CHECK(t.live_bytes == live && (t.missed_lock + t.unmatched_free) * 500u >= t.live_bytes && t.missed_lock < total / 1000u,
          "stress live=%llu ledger=%llu missed=%llu unmatched=%llu", (unsigned long long)t.live_bytes, (unsigned long long)live,
          (unsigned long long)t.missed_lock, (unsigned long long)t.unmatched_free);
    CHECK(n >= STRESS_THREADS && allocs + t.missed_lock >= total - total / 1000u && allocs <= total, "stress threads=%u allocs=%llu", n, (unsigned long long)allocs);
}

/* the hook cost with the ledger (info, and a generous bound: the hooks must stay cheap enough to leave on) */
static void test_cost(void)
{
    ps5wl_census_reset();
    ps5wl_census_thread_set(1, 0);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    const unsigned n = 200000;
    for (unsigned i = 0; i < n; ++i) {
        ps5wl_census_alloc(arena + (size_t)(i & 0x3fffu) * 16u, 128, pcs_exe);
        ps5wl_census_free(arena + (size_t)(i & 0x3fffu) * 16u);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double ns = ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / n;
    printf("hook cost: %.0f ns per alloc+free pair\n", ns);
    CHECK(ns < 2000.0, "hook cost %.0f ns", ns);
}

int main(void)
{
    test_ledger();
    test_stress();
    test_cost();
    if (failures) { printf("HEAP_ACCOUNT FAIL (%d)\n", failures); return 1; }
    puts("HEAP_ACCOUNT PASS");
    return 0;
}
