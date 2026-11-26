/* Exact-count tests of the census core (common/census): sites, live bytes, size classes, free matching incl. collision chains, partial unmaps,
 * module resolution, concurrent hooks, and agreement with glibc's own accounting. Built against a (possibly mutated) copy of the core by
 * conformance/census_test.py; exit status 0 and "CENSUS_FIXTURE PASS" on success.  cc -O1 -pthread census_fixture.c <core>/ps5wl_census.c ps5wl_vmcensus.c */
#define _GNU_SOURCE
#include "ps5wl_census.h"
#include "ps5wl_vmcensus.h"

#include <malloc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const char __ehdr_start;

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL %s:%d %s: ", __FILE__, __LINE__, #cond); printf(__VA_ARGS__); printf("\n"); } } while (0)

static char lines[256][1100];
static unsigned nlines;
static void emit(void *ctx, const char *l) { (void)ctx; if (nlines < 256) snprintf(lines[nlines++], sizeof(lines[0]), "%s", l); }
static const char *find_line(const char *needle)
{
    for (unsigned i = 0; i < nlines; ++i) if (strstr(lines[i], needle)) return lines[i];
    return NULL;
}
static unsigned long long field(const char *line, const char *name)
{
    const char *p = strstr(line, name);
    return p ? strtoull(p + strlen(name), NULL, 10) : ~0ull;
}

static void test_sites_and_classes(void)
{
    ps5wl_census_reset();
    static char blocks[1000][8];                 /* addresses only; the census never dereferences them */
    const uintptr_t a[3] = {0x1000, 0x2000, 0x3000}, b[3] = {0x1000, 0x2000, 0x3001}, c[3] = {0x1111, 0x2222, 0x3333};
    for (int i = 0; i < 1000; ++i) ps5wl_census_alloc(blocks[i], 4096, a);
    for (int i = 0; i < 300; ++i) ps5wl_census_alloc(blocks[i] + 1000000 + i * 16, 130000, b);   /* same two pcs, third differs: another site */
    for (int i = 0; i < 10; ++i) ps5wl_census_alloc(blocks[i] + 2000000 + i * 16, 100, c);
    uint64_t ln, lb, an, fn;
    CHECK(ps5wl_census_site_live(a, 0, &ln, &lb, &an, &fn) && ln == 1000 && lb == 4096000 && an == 1000 && fn == 0, "site a n=%llu b=%llu", (unsigned long long)ln, (unsigned long long)lb);
    CHECK(ps5wl_census_site_live(b, 0, &ln, &lb, NULL, NULL) && ln == 300 && lb == 39000000, "site b (third pc differs) n=%llu b=%llu", (unsigned long long)ln, (unsigned long long)lb);
    CHECK(ps5wl_census_site_live(c, 0, &ln, &lb, NULL, NULL) && ln == 10 && lb == 1000, "site c");
    for (int i = 0; i < 400; ++i) ps5wl_census_free(blocks[i]);
    CHECK(ps5wl_census_site_live(a, 0, &ln, &lb, &an, &fn) && ln == 600 && lb == 2457600 && an == 1000 && fn == 400, "after 400 frees n=%llu b=%llu f=%llu", (unsigned long long)ln, (unsigned long long)lb, (unsigned long long)fn);
    ps5wl_census_free(blocks[0]);              /* second free of the same address */
    ps5wl_census_free((void *)0x1234560);      /* never allocated */
    struct ps5wl_census_totals t;
    ps5wl_census_totals(&t);
    CHECK(t.unmatched_free == 2, "unmatched=%llu", (unsigned long long)t.unmatched_free);
    CHECK(t.live_n == 600 + 300 + 10 && t.live_bytes == 2457600 + 39000000 + 1000, "totals n=%llu b=%llu", (unsigned long long)t.live_n, (unsigned long long)t.live_bytes);
    CHECK(t.alloc_n == 1310 && t.free_n == 400, "alloc/free %llu/%llu", (unsigned long long)t.alloc_n, (unsigned long long)t.free_n);
    nlines = 0;
    ps5wl_census_report(emit, NULL, NULL, 4);
    const char *top = find_line("top-live rank=1 ");
    CHECK(top && field(top, "live_bytes=") == 39000000 && strstr(top, "classes=c17:300"), "top-live line: %s", top ? top : "(none)");   /* 130000 B: class 17 = [64K,128K)? see below */
    const char *cls = find_line("live-classes");
    CHECK(cls && strstr(cls, "c13=600/2400K"), "class line: %s", cls ? cls : "(none)");   /* 4096 -> class 13 ([4096,8192)) */
}

static void test_growth_and_churn(void)
{
    ps5wl_census_reset();
    static char blocks[5000][4];
    const uintptr_t a[3] = {0xa1, 0xa2, 0xa3}, b[3] = {0xb1, 0xb2, 0xb3};
    for (int i = 0; i < 100; ++i) ps5wl_census_alloc(blocks[i], 1000, a);
    nlines = 0; ps5wl_census_report(emit, NULL, NULL, 4);        /* baseline */
    for (int i = 100; i < 600; ++i) ps5wl_census_alloc(blocks[i], 1000, a);
    for (int i = 0; i < 4000; ++i) { ps5wl_census_alloc(blocks[600 + i], 64, b); ps5wl_census_free(blocks[600 + i]); }
    nlines = 0; ps5wl_census_report(emit, NULL, NULL, 4);
    const char *g = find_line("top-growth rank=1 ");
    CHECK(g && field(g, "key=") == 500000 && field(g, "live_n=") == 600, "growth: %s", g ? g : "(none)");
    const char *ch = find_line("top-churn rank=1 ");
    CHECK(ch && field(ch, "key=") == 4000 && field(ch, "live_n=") == 0 && field(ch, "free_n=") == 4000, "churn: %s", ch ? ch : "(none)");
}

static void test_collision_chains(void)
{
    ps5wl_census_reset();
    /* many addresses, freed in an order that exercises backward-shift deletion in a crowded shard */
    enum { N = 60000 };
    const uintptr_t a[3] = {7, 8, 9};
    for (uintptr_t i = 0; i < N; ++i) ps5wl_census_alloc((void *)(0x10000000u + i * 64), 64, a);
    for (uintptr_t i = 0; i < N; i += 2) ps5wl_census_free((void *)(0x10000000u + i * 64));
    for (long i = N - 1; i >= 1; i -= 2) ps5wl_census_free((void *)(0x10000000u + i * 64));
    struct ps5wl_census_totals t;
    ps5wl_census_totals(&t);
    CHECK(t.live_n == 0 && t.live_bytes == 0 && t.unmatched_free == 0, "live=%llu bytes=%llu unmatched=%llu (a free was not found after other deletions)",
          (unsigned long long)t.live_n, (unsigned long long)t.live_bytes, (unsigned long long)t.unmatched_free);
    CHECK(t.table_full == 0 && t.missed_lock == 0, "table_full=%llu missed=%llu", (unsigned long long)t.table_full, (unsigned long long)t.missed_lock);
}

static void test_maps(void)
{
    ps5wl_census_reset();
    const uintptr_t s[3] = {0xe1, 0xe2, 0xe3};
    ps5wl_census_map((void *)0x40000000, 1u << 20, s);
    uint64_t ln, lb;
    CHECK(ps5wl_census_site_live(s, 1, &ln, &lb, NULL, NULL) && ln == 1 && lb == (1u << 20), "map live");
    ps5wl_census_unmap((void *)(0x40000000 + (256u << 10)), 256u << 10);      /* cut the middle out: two pieces remain */
    CHECK(ps5wl_census_site_live(s, 1, &ln, &lb, NULL, NULL) && ln == 2 && lb == (768u << 10), "after cut n=%llu b=%llu", (unsigned long long)ln, (unsigned long long)lb);
    ps5wl_census_unmap((void *)0x40000000, 1u << 20);
    CHECK(ps5wl_census_site_live(s, 1, &ln, &lb, NULL, NULL) && ln == 0 && lb == 0, "after full unmap n=%llu b=%llu", (unsigned long long)ln, (unsigned long long)lb);
}

static void test_modules_and_walk(void)
{
    ps5wl_census_reset();
    CHECK(ps5wl_census_module_from_elf(&__ehdr_start, "census_fixture") == 0, "module_from_elf");
    uintptr_t pcs[3];
    ps5wl_census_walk((uintptr_t)__builtin_frame_address(0), pcs);
    CHECK(pcs[0] != 0, "walk returned no pc");
    static char block[8];
    uintptr_t here[3] = {(uintptr_t)&test_modules_and_walk, 0x5, 0};
    ps5wl_census_alloc(block, 77, here);
    nlines = 0;
    ps5wl_census_report(emit, NULL, NULL, 2);
    const char *top = find_line("top-live rank=1 ");
    CHECK(top && strstr(top, "pc0=census_fixture+0x"), "module resolution: %s", top ? top : "(none)");
}

struct worker { unsigned id; };
static void *worker_main(void *arg)
{
    const unsigned id = ((struct worker *)arg)->id;
    const uintptr_t pcs[3] = {0xc0 + id, 0xd0, 0xe0};
    uintptr_t base = 0x100000000ull * (id + 1);
    for (unsigned r = 0; r < 200; ++r) {
        for (unsigned i = 0; i < 500; ++i) ps5wl_census_alloc((void *)(base + (r * 500u + i) * 32u), 32 + id, pcs);
        for (unsigned i = 0; i < 500; ++i) ps5wl_census_free((void *)(base + (r * 500u + i) * 32u));
    }
    for (unsigned i = 0; i < 1000; ++i) ps5wl_census_alloc((void *)(base + 0x80000000ull + i * 32u), 32 + id, pcs);   /* these stay live */
    return NULL;
}

static void test_threads(void)
{
    ps5wl_census_reset();
    enum { T = 8 };
    pthread_t th[T];
    struct worker w[T];
    for (unsigned i = 0; i < T; ++i) { w[i].id = i; pthread_create(&th[i], NULL, worker_main, &w[i]); }
    for (unsigned i = 0; i < T; ++i) pthread_join(th[i], NULL);
    struct ps5wl_census_totals t;
    ps5wl_census_totals(&t);
    uint64_t expect = 0;
    for (unsigned i = 0; i < T; ++i) expect += 1000ull * (32 + i);
    CHECK(t.missed_lock == 0, "missed_lock=%llu (lock contention dropped events)", (unsigned long long)t.missed_lock);
    CHECK(t.live_n == 8000 && t.live_bytes == expect, "threads live n=%llu b=%llu want 8000/%llu", (unsigned long long)t.live_n, (unsigned long long)t.live_bytes, (unsigned long long)expect);
    CHECK(t.alloc_n == 8u * (100000u + 1000u) && t.free_n == 8u * 100000u, "alloc/free %llu/%llu", (unsigned long long)t.alloc_n, (unsigned long long)t.free_n);
    CHECK(t.xfree_n == 0 && t.xfree_bytes == 0, "same-thread frees counted as cross-thread: xfree n=%llu b=%llu", (unsigned long long)t.xfree_n,
          (unsigned long long)t.xfree_bytes);
}

/* Blocks allocated by this thread, 2000 of them freed by another thread (500 before a report, 1500 after it) and 1000 by this one: exactly the 2000
 * are cross-thread frees; the report after the second batch ranks the site in top-xfree with the 1500 frees made since the previous report. */
static uintptr_t xbase = 0x900000000ull;
struct xrange { unsigned lo, hi; };
static void *xfree_main(void *arg)
{
    const struct xrange *r = arg;
    for (unsigned i = r->lo; i < r->hi; ++i) ps5wl_census_free((void *)(xbase + i * 128u));
    return NULL;
}

static void test_cross_thread(void)
{
    ps5wl_census_reset();
    const uintptr_t pcs[3] = {0x4440, 0x4441, 0x4442}, other[3] = {0x5550, 0x5551, 0x5552};
    for (unsigned i = 0; i < 3000; ++i) ps5wl_census_alloc((void *)(xbase + i * 128u), 100, pcs);
    for (unsigned i = 0; i < 50; ++i) ps5wl_census_alloc((void *)(xbase + 0x1000000u + i * 64u), 40, other);
    pthread_t th;
    struct xrange first = {0, 500}, second = {500, 2000};
    pthread_create(&th, NULL, xfree_main, &first);
    pthread_join(th, NULL);
    nlines = 0;
    ps5wl_census_report(emit, NULL, NULL, 4);      /* baseline: the next report's top-xfree counts from here */
    pthread_create(&th, NULL, xfree_main, &second);
    pthread_join(th, NULL);
    for (unsigned i = 2000; i < 3000; ++i) ps5wl_census_free((void *)(xbase + i * 128u));
    for (unsigned i = 0; i < 50; ++i) ps5wl_census_free((void *)(xbase + 0x1000000u + i * 64u));
    struct ps5wl_census_totals t;
    ps5wl_census_totals(&t);
    CHECK(t.xfree_n == 2000 && t.xfree_bytes == 200000, "cross-thread frees n=%llu b=%llu want 2000/200000", (unsigned long long)t.xfree_n,
          (unsigned long long)t.xfree_bytes);
    CHECK(t.live_n == 0 && t.free_n == 3050, "after the frees live=%llu free=%llu", (unsigned long long)t.live_n, (unsigned long long)t.free_n);
    nlines = 0;
    ps5wl_census_report(emit, NULL, NULL, 4);
    const char *x = find_line("top-xfree rank=1 ");
    CHECK(x && field(x, "key=") == 150000 && field(x, "xfree_n=") == 2000 && strstr(x, "pc0=0x4440"), "top-xfree line: %s", x ? x : "(none)");
    CHECK(!find_line("top-xfree rank=2 "), "a same-thread site in top-xfree: %s", find_line("top-xfree rank=2 ") ? find_line("top-xfree rank=2 ") : "");
    const char *tot = find_line("census: totals");
    CHECK(tot && field(tot, "xfree_n=") == 2000 && field(tot, "xfree_bytes=") == 200000, "totals line: %s", tot ? tot : "(none)");
    const char *xc = find_line("census: xfree-classes");
    CHECK(xc && strstr(xc, " c7=2000/195K") && !strstr(xc, " c6="), "xfree-classes line (100-byte blocks are class 7): %s", xc ? xc : "(none)");
}

static void test_glibc_agreement(void)
{
    ps5wl_census_reset();
    struct mallinfo2 before = mallinfo2();
    enum { N = 20000 };
    static void *p[N];
    const uintptr_t pcs[3] = {0x77, 0x78, 0x79};
    for (int i = 0; i < N; ++i) {
        p[i] = malloc((size_t)(24 + (i * 37) % 3000));
        ps5wl_census_alloc(p[i], malloc_usable_size(p[i]), pcs);
    }
    struct mallinfo2 after = mallinfo2();
    struct ps5wl_census_totals t;
    ps5wl_census_totals(&t);
    const double glibc = (double)(after.uordblks - before.uordblks);
    CHECK(t.live_bytes > glibc * 0.9 && t.live_bytes < glibc * 1.05, "census live %llu vs glibc in-use delta %.0f", (unsigned long long)t.live_bytes, glibc);
    for (int i = 0; i < N; ++i) { ps5wl_census_free(p[i]); free(p[i]); }
    ps5wl_census_totals(&t);
    CHECK(t.live_n == 0 && t.live_bytes == 0, "after frees live n=%llu", (unsigned long long)t.live_n);
}

static void test_vmcensus(void)
{
    ps5wl_vmcensus_reset();
    struct ps5wl_vm_entry e[6] = {
        {0x1000, 0x21000, 0, 3, 7, 0, 0, 0x20000, 0},                /* 128K rw anon */
        {0x21000, 0x22000, 0, 0, 7, 0, 0, 0, 0},                     /* adjacent guard: prot ---, different attrs */
        {0x22000, 0x42000, 0, 3, 7, 0, 0, 0x20000, 0},               /* adjacent 128K rw anon */
        {0x100000, 0x120000, 0, 3, 7, 0, 0, 0x20000, 0},
        {0x120000, 0x140000, 0, 3, 7, 0, 0, 0x20000, 0},             /* adjacent, SAME attrs: the kernel would have merged these */
        {0x200000, 0x210000, 0, 5, 7, 2, 0, 0x10000, 1},
    };
    nlines = 0;
    ps5wl_vmcensus_report(e, 6, 4096, 8, emit, NULL);
    const char *tot = find_line("vmcensus: entries=");
    CHECK(tot && field(tot, "entries=") == 6 && strstr(tot, "(first sample)"), "first: %s", tot ? tot : "(none)");
    CHECK(tot && field(tot, "adjacent_same_attrs=") == 1 && field(tot, "adjacent_different_attrs=") == 2, "adjacency: %s", tot ? tot : "(none)");
    CHECK(find_line("adjacent-pair rank=1 "), "pair line");
    struct ps5wl_vm_entry g[8];
    memcpy(g, e, sizeof(e));
    g[6] = (struct ps5wl_vm_entry){0x300000, 0x320000, 0, 3, 7, 0, 0, 0x20000, 0};
    g[7] = (struct ps5wl_vm_entry){0x340000, 0x360000, 0, 3, 7, 0, 0, 0x20000, 0};
    nlines = 0;
    ps5wl_vmcensus_report(g, 8, 4096, 8, emit, NULL);
    tot = find_line("vmcensus: entries=");
    CHECK(tot && field(tot, "new_since_last=") == 2 && field(tot, "new_bytes=") == 0x40000, "second: %s", tot ? tot : "(none)");
    const char *n1 = find_line("vmcensus: new start=0x340000 ");
    CHECK(n1 && strstr(n1, "gap_before=131072") , "newest entry line: %s", n1 ? n1 : "(none)");
}

int main(void)
{
    test_sites_and_classes();
    test_growth_and_churn();
    test_collision_chains();
    test_maps();
    test_modules_and_walk();
    test_threads();
    test_cross_thread();
    test_glibc_agreement();
    test_vmcensus();
    printf("CENSUS_FIXTURE %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures != 0;
}
