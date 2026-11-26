#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "backend/ps5/alloc_site.h"
#include "ps5wl_census.h"
#include <malloc.h>
#if CENSUS_ROUTE
#include "ps5wl_alloc.h"   /* census + process allocator: executable and DSO heaps are the layer's arena */
#endif

void *dso_site_malloc(size_t), *dso_site_calloc(size_t), *dso_site_aligned(size_t), *dso_site_realloc(void *, size_t), *dso_site_map(size_t);
void dso_site_free(void *), dso_site_unmap(void *, size_t), dso_site_free_foreign(void);

#include <stdarg.h>
static char capture[1 << 20];
static size_t capture_n;
void stub_wlr_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (capture_n < sizeof(capture) - 1) capture_n += (size_t)vsnprintf(capture + capture_n, sizeof(capture) - capture_n, fmt, ap);
    va_end(ap);
}

static int mm_add, mm_rm;
void ps5wl_mmap_census_add(void *a, size_t l, void *pc) { (void)a; (void)l; (void)pc; mm_add++; }
void ps5wl_mmap_census_remove(void *a, size_t l) { (void)a; (void)l; mm_rm++; }

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAIL %d: %s: ", __LINE__, #c); printf(__VA_ARGS__); printf("\n"); } } while (0)
__attribute__((noinline)) static void *exe_site(size_t n) { return malloc(n); }
__attribute__((noinline)) static void *exe_site2(size_t n) { return calloc(1, n); }
__attribute__((noinline)) static void *exe_site3(void *q, size_t n) { return realloc(q, n); }

int main(void)
{
    enum { N = 400 };
    static void *dm[N], *dc[N], *da[N], *dr[N], *dmap[N], *em[N], *ec[N], *er[N];
    void *keep = malloc(10);                     /* baseline noise */
    for (int i = 0; i < N; ++i) {
        em[i] = exe_site(3000);                  /* executable: --wrap path */
        ec[i] = exe_site2(500);
        er[i] = exe_site3(NULL, 100);
        dm[i] = dso_site_malloc(1000);           /* DSO: dso wrap path */
        dc[i] = dso_site_calloc(2000);
        da[i] = dso_site_aligned(4000);
        dr[i] = dso_site_realloc(NULL, 100);
        dr[i] = dso_site_realloc(dr[i], 150000);  /* grows: old size must leave the books, new size enter them */
        dmap[i] = dso_site_map(65536);
    }
    for (int i = 0; i < N; ++i) er[i] = exe_site3(er[i], 7000);   /* executable realloc growth, after its neighbours exist: the block moves */
#if CENSUS_ROUTE
    for (int i = 0; i < N; ++i) {               /* every heap block, executable or DSO, comes from the arena */
        CHECK(ps5wl_alloc_owns(em[i]) && ps5wl_alloc_owns(ec[i]) && ps5wl_alloc_owns(er[i]), "executable block %d not from the arena", i);
        CHECK(ps5wl_alloc_owns(dm[i]) && ps5wl_alloc_owns(dc[i]) && ps5wl_alloc_owns(da[i]) && ps5wl_alloc_owns(dr[i]), "DSO block %d not from the arena", i);
        if (failures) break;
    }
    CHECK(((uintptr_t)da[1] & 63) == 0, "DSO posix_memalign(64) misaligned: %p", da[1]);
    for (int i = 0; i < 2000; ++i) CHECK(((unsigned char *)dc[1])[i] == 0, "DSO calloc not zeroed at %d", i);
#endif
    /* expected live bytes = what each allocator says the live blocks hold (the census records usable sizes) */
    uint64_t usable_live = 0, usable_em = 0, usable_dc = 0, usable_da = 0;
    for (int i = 1; i < N; i += 2) {
        usable_live += malloc_usable_size(em[i]) + malloc_usable_size(ec[i]) + malloc_usable_size(er[i]) + malloc_usable_size(dm[i]) +
                       malloc_usable_size(dc[i]) + malloc_usable_size(da[i]) + malloc_usable_size(dr[i]);
        usable_em += malloc_usable_size(em[i]);
        usable_dc += malloc_usable_size(dc[i]);
        usable_da += malloc_usable_size(da[i]);
    }
    for (int i = 0; i < N; i += 2) {              /* free half of everything; the executable frees DSO blocks (cross-module) */
        free(dm[i]); dso_site_free(dc[i]); free(da[i]); free(dr[i]); dso_site_unmap(dmap[i], 65536);
        free(em[i]); free(ec[i]); free(er[i]);
    }
    for (int i = 0; i < 50; ++i) dso_site_free(exe_site(5000));   /* the DSO frees executable blocks (Mesa frees what vrend/vkr allocated) */
    ps5wl_alloc_site_report();
    struct ps5wl_census_totals t;
    ps5wl_census_totals(&t);
    /* live: 200 of each of 7 sites (em, ec, dm, dc, da, dr(realloc), dmap) + keep */
    const uint64_t heap_live = 200ull * (3000 + 500 + 7000 + 1000 + 2000 + 4000 + 150000);
    CHECK(usable_live >= heap_live && usable_live < heap_live * 115 / 100, "usable sizes %llu vs requested %llu", (unsigned long long)usable_live,
          (unsigned long long)heap_live);
    CHECK(t.unmatched_free == 0, "unmatched frees %llu (a free was not matched to its allocation across module boundaries)", (unsigned long long)t.unmatched_free);
    CHECK(t.live_n == 1400 && t.live_bytes >= usable_live && t.live_bytes < usable_live + 4096,
          "heap live n=%llu bytes=%llu want 1400 / %llu", (unsigned long long)t.live_n, (unsigned long long)t.live_bytes, (unsigned long long)usable_live);
    CHECK(t.sites_used >= 10, "only %llu sites: call sites were merged (frame walk lost the caller)", (unsigned long long)t.sites_used);
#if CENSUS_ROUTE
    /* the one executable anonymous mapping is the layer's arena reservation (mimalloc maps it through the executable's wrapped mmap) */
    struct ps5wl_alloc_stats arena;
    ps5wl_alloc_get_stats(&arena);
    const unsigned long long exe_maps = 1, exe_map_bytes = arena.arena_bytes;
#else
    const unsigned long long exe_maps = 0, exe_map_bytes = 0;
#endif
    CHECK(t.map_live_n == 200 + exe_maps && t.map_live_bytes == 200ull * 65536 + exe_map_bytes, "map live n=%llu bytes=%llu",
          (unsigned long long)t.map_live_n, (unsigned long long)t.map_live_bytes);
    CHECK(mm_add == (int)exe_maps && mm_rm == 0, "exe mmap feed %d/%d (executable maps: %llu)", mm_add, mm_rm, exe_maps);   /* DSO maps are reported, not executable ones */
    (void)keep;
    /* the executable's own 3000-byte site (200 live) must be attributed to a module+offset, not to nothing */
    const char *line = strstr(capture, "top-live rank=1 ");
    int exe_attributed = 0, dso_attributed = 0;
    char exe_live[48], dso_live_c[48], dso_live_a[48];
    snprintf(exe_live, sizeof(exe_live), "live_bytes=%llu ", (unsigned long long)usable_em);
    snprintf(dso_live_c, sizeof(dso_live_c), "live_bytes=%llu ", (unsigned long long)usable_dc);
    snprintf(dso_live_a, sizeof(dso_live_a), "live_bytes=%llu ", (unsigned long long)usable_da);
    for (const char *l = line; l && *l;) {
        const char *e = strchr(l, '\n');
        size_t n = e ? (size_t)(e - l) : strlen(l);
        if (strstr(l, "top-live") && n < 600 && memmem(l, n, exe_live, strlen(exe_live)) && memmem(l, n, "pc0=ps5wl+0x", 12)) exe_attributed = 1;
        if (strstr(l, "top-live") && (memmem(l, n, dso_live_c, strlen(dso_live_c)) || memmem(l, n, dso_live_a, strlen(dso_live_a))) && memmem(l, n, "pc0=libdso.so+0x", 16)) dso_attributed = 1;
        l = e ? e + 1 : NULL;
    }
    CHECK(exe_attributed, "executable site (3000 B x 200) is not attributed to ps5wl+offset");
    CHECK(dso_attributed, "DSO site (2000 B calloc x 200 + 4000 B aligned) is not attributed to libdso.so+offset");
    dso_site_free_foreign();                      /* a libc block freed by the DSO: must reach libc (route: by address), not crash */
#if CENSUS_ROUTE
    struct ps5wl_alloc_stats st;
    ps5wl_alloc_get_stats(&st);
    CHECK(st.state == 2 && st.misrouted == 0 && st.fallback_exhausted == 0, "layer state=%d misrouted=%lu exhausted=%lu", st.state, st.misrouted,
          st.fallback_exhausted);
#endif
    printf("CENSUS_WRAP_DONE failures=%d\n", failures);
    return failures != 0;
}
