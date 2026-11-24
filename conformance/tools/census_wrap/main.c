#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "backend/ps5/alloc_site.h"
#include "ps5wl_census.h"

void *dso_site_malloc(size_t), *dso_site_calloc(size_t), *dso_site_aligned(size_t), *dso_site_realloc(void *, size_t), *dso_site_map(size_t);
void dso_site_free(void *), dso_site_unmap(void *, size_t);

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
    for (int i = 0; i < N; i += 2) {              /* free half of everything; the executable frees DSO blocks (cross-module) */
        free(dm[i]); dso_site_free(dc[i]); free(da[i]); free(dr[i]); dso_site_unmap(dmap[i], 65536);
        free(em[i]); free(ec[i]); free(er[i]);
    }
    ps5wl_alloc_site_report();
    struct ps5wl_census_totals t;
    ps5wl_census_totals(&t);
    /* live: 200 of each of 7 sites (em, ec, dm, dc, da, dr(realloc), dmap) + keep */
    const uint64_t heap_live = 200ull * (3000 + 500 + 7000 + 1000 + 2000 + 4000 + 150000);
    CHECK(t.unmatched_free == 0, "unmatched frees %llu (a free was not matched to its allocation across module boundaries)", (unsigned long long)t.unmatched_free);
    CHECK(t.live_n == 1400 && t.live_bytes >= heap_live && t.live_bytes < heap_live * 102 / 100,
          "heap live n=%llu bytes=%llu want 1400 / ~%llu", (unsigned long long)t.live_n, (unsigned long long)t.live_bytes, (unsigned long long)heap_live);
    CHECK(t.sites_used >= 10, "only %llu sites: call sites were merged (frame walk lost the caller)", (unsigned long long)t.sites_used);
    CHECK(t.map_live_n == 200 && t.map_live_bytes == 200ull * 65536, "map live n=%llu bytes=%llu", (unsigned long long)t.map_live_n, (unsigned long long)t.map_live_bytes);
    CHECK(mm_add == 0 && mm_rm == 0, "exe mmap feed %d/%d (executable made no anonymous mmap)", mm_add, mm_rm);   /* DSO maps are reported, not executable ones */
    (void)keep;
    /* the executable's own 3000-byte site (200 live) must be attributed to a module+offset, not to nothing */
    const char *line = strstr(capture, "top-live rank=1 ");
    int exe_attributed = 0, dso_attributed = 0;
    for (const char *l = line; l && *l;) {
        const char *e = strchr(l, '\n');
        size_t n = e ? (size_t)(e - l) : strlen(l);
        if (strstr(l, "top-live") && n < 600 && memmem(l, n, "live_bytes=600000 ", 18) && memmem(l, n, "pc0=ps5wl+0x", 12)) exe_attributed = 1;
        if (strstr(l, "top-live") && memmem(l, n, "live_bytes=801600 ", 18) && memmem(l, n, "pc0=libdso.so+0x", 16)) dso_attributed = 1;
        l = e ? e + 1 : NULL;
    }
    CHECK(exe_attributed, "executable site (3000 B x 200) is not attributed to ps5wl+offset");
    CHECK(dso_attributed, "DSO site (2000 B calloc x 200 + 4000 B aligned) is not attributed to libdso.so+offset");
    printf("CENSUS_WRAP_DONE failures=%d\n", failures);
    return failures != 0;
}
