/* Host test of the Venus pool drawing its grown chunks from the GPU balloon's arena (ps5wl_venus_ops dmem_alloc / dmem_free) against the
 * fake SDK of ps5-venus-grow.c (a physical-range model).  The guest donation is one occupied range [1,9) GiB; arena runs are carved inside it and
 * mapped with the SDK's map call like any direct-memory offset, but are never allocated from or released to the SDK.
 * cc -std=c11 -Wall -Wextra -Werror -pthread -D_POSIX_C_SOURCE=200809L -Igpu-server/include gpu-server/tests/ps5-venus-balloon.c -o build/venus-balloon && build/venus-balloon */
#define _POSIX_C_SOURCE 200809L
#include "../vtest/ps5_venus_pool.h"
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define MIB (1024ull * 1024)
#define GIB (1024ull * MIB)
#define TOTAL (12 * (int64_t)GIB)

/* ---- fake physical memory: a list of occupied [start,end) ranges + their mappings ---- */
struct occ { int64_t start, end; void *map; int mapped; };
static struct occ occ[64];
static unsigned nocc;
#define DONOR_S (1 * (int64_t)GIB)
#define DONOR_E (9 * (int64_t)GIB)
static struct { void *map; int64_t start; size_t len; } amap[16];
static unsigned sdk_allocs, sdk_releases, sdk_maps, sdk_unmaps, sdk_mprotects;
static int fail_next_alloc, fail_next_export;

static void take(int64_t s, int64_t e) { assert(nocc < 64); occ[nocc++] = (struct occ){s, e, NULL, 0}; }
static int overlaps(int64_t s, int64_t e) { for (unsigned i = 0; i < nocc; i++) if (s < occ[i].end && e > occ[i].start) return 1; return 0; }

int64_t sceKernelGetDirectMemorySize(void) { return TOTAL; }
int32_t sceKernelAvailableDirectMemorySize(int64_t begin, int64_t end, size_t align, int64_t *start, size_t *available)
{
    /* largest free run inside [begin,end) with start aligned to `align` (first one with the largest size) */
    int64_t best_s = -1; size_t best = 0;
    int64_t cur = begin;
    while (cur < end) {
        cur = (cur + (int64_t)align - 1) & ~((int64_t)align - 1);
        if (cur >= end) break;
        int64_t blocked_end = -1;
        for (unsigned i = 0; i < nocc; i++) if (cur >= occ[i].start && cur < occ[i].end) blocked_end = occ[i].end;
        if (blocked_end >= 0) { cur = blocked_end; continue; }
        int64_t run_end = end;
        for (unsigned i = 0; i < nocc; i++) if (occ[i].start >= cur && occ[i].start < run_end) run_end = occ[i].start;
        if ((size_t)(run_end - cur) > best) { best = (size_t)(run_end - cur); best_s = cur; }
        cur = run_end;
    }
    *start = best_s; *available = best;
    return best ? 0 : -1;
}
int32_t sceKernelAllocateDirectMemory(int64_t begin, int64_t end, size_t bytes, size_t align, int type, int64_t *out)
{
    (void)type; (void)align;
    sdk_allocs++;
    if (fail_next_alloc) { fail_next_alloc = 0; return -1; }
    assert(begin == end - (int64_t)bytes);
    if (overlaps(begin, end)) return -1;
    take(begin, end);
    *out = begin;
    return 0;
}
int32_t sceKernelMapDirectMemory(void **out, size_t bytes, int prot, int flags, int64_t start, size_t align)
{
    (void)prot; (void)flags;
    sdk_maps++;
    for (unsigned i = 0; i < nocc; i++) if (occ[i].start == start && (size_t)(occ[i].end - occ[i].start) == bytes) {
        assert(!occ[i].mapped);
        assert(!posix_memalign(&occ[i].map, align, bytes));
        occ[i].mapped = 1;
        *out = occ[i].map;
        return 0;
    }
    for (unsigned i = 0; i < nocc; i++) if (occ[i].start == DONOR_S && start >= DONOR_S && start + (int64_t)bytes <= DONOR_E) {   /* inside the guest donation */
        for (unsigned m = 0; m < 16; m++) if (!amap[m].map) {
            assert(!posix_memalign(&amap[m].map, align, bytes));
            amap[m].start = start; amap[m].len = bytes;
            *out = amap[m].map;
            return 0;
        }
    }
    return -1;
}
int32_t sceKernelMunmap(void *address, size_t bytes)
{
    (void)bytes;
    sdk_unmaps++;
    for (unsigned m = 0; m < 16; m++) if (amap[m].map == address) { free(address); amap[m].map = NULL; return 0; }
    for (unsigned i = 0; i < nocc; i++) if (occ[i].map == address && occ[i].mapped) { free(occ[i].map); occ[i].map = NULL; occ[i].mapped = 0; return 0; }
    return -1;
}
int32_t sceKernelMprotect(void *address, size_t bytes, int prot)   /* the pool's one GPU grant per mapped chunk */
{
    (void)address; (void)bytes;
    assert(prot == PS5WL_VENUS_GPU_PROT);
    sdk_mprotects++;
    return 0;
}
int32_t sceKernelReleaseDirectMemory(int64_t start, size_t bytes)
{
    sdk_releases++;
    for (unsigned i = 0; i < nocc; i++) if (occ[i].start == start && (size_t)(occ[i].end - occ[i].start) == bytes) {
        assert(!occ[i].mapped);
        occ[i] = occ[--nocc];
        return 0;
    }
    return -1;
}

/* ---- the real admission policy (core/gpu_budget.c): direct kinds share one limit with RADV, SLICE is bounded by POOL ---- */
#include "../core/gpu_budget.c"
static size_t pool_live(void) { struct ps5wl_gpu_budget_snapshot sn; ps5wl_gpu_budget_snapshot(&sn); return (size_t)sn.live[PS5WL_GPU_BUDGET_VENUS_POOL]; }
#define radv_take(n) assert(!ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, (n)))
#define radv_give(n) ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_RADV_BO, (n))

static unsigned grew_logs, trimmed_logs, deferred_logs, refused_logs;
static void test_log(const char *f, ...)
{
    if (getenv("VTRACE")) { va_list ap; va_start(ap, f); vfprintf(stderr, f, ap); va_end(ap); fputc('\n', stderr); }
    if (strstr(f, "venus direct grew")) grew_logs++;
    if (strstr(f, "venus direct trimmed")) trimmed_logs++;
    if (strstr(f, "deferred")) deferred_logs++;
    if (strstr(f, "grow refused")) refused_logs++;
}

/* ---- fake core side ---- */
static uint64_t next_handle = 0x100;
static struct { uint64_t handle; void *map; size_t len; } exports[16];
static unsigned nexports, busy_slots;
static int export_range(void *address, size_t length, uint64_t *handle)
{
    if (fail_next_export) { fail_next_export = 0; return -EFBIG; }
    assert(nexports < 16);
    exports[nexports].handle = next_handle; exports[nexports].map = address; exports[nexports].len = length; nexports++;
    *handle = next_handle++;
    return 0;
}
static int release_range(uint64_t handle)
{
    if (busy_slots) return -EBUSY;                     /* the core refuses RELEASE while a guest blob slot maps the pool */
    for (unsigned i = 0; i < nexports; i++) if (exports[i].handle == handle) { exports[i] = exports[--nexports]; return 0; }
    return -ENOENT;
}


/* ---- fake arena: runs carved from the donation, 2 MiB aligned; a call log ---- */
static struct { int64_t start; size_t len } runs[16];
static unsigned nruns, arena_allocs, arena_frees, arena_rc_next, bad_dm_next;
static int64_t arena_bump = DONOR_S + 4 * (int64_t)GIB;
static int arena_alloc(size_t len, size_t align, int64_t *dm)
{
    (void)align;
    arena_allocs++;
    if (arena_rc_next) { int rc = arena_rc_next; arena_rc_next = 0; return rc; }
    assert(nruns < 16 && arena_bump + (int64_t)len <= DONOR_E);
    *dm = arena_bump + (bad_dm_next ? 4096 : 0);
    bad_dm_next = 0;
    runs[nruns].start = *dm; runs[nruns].len = len; nruns++;
    arena_bump += (int64_t)len;
    return 0;
}
static int arena_free(int64_t dm, size_t len)
{
    arena_frees++;
    for (unsigned i = 0; i < nruns; i++) if (runs[i].start == dm && runs[i].len == len) { runs[i] = runs[--nruns]; return 0; }
    return -ENOENT;
}
static const struct ps5wl_venus_ops ops = { export_range, release_range, arena_alloc, arena_free };

static size_t pool_capacity(void) { size_t l, f; assert(!ps5wl_venus_capacity(&l, &f)); return l; }

int main(void)
{
    take(0, 256 * (int64_t)MIB);
    assert(!ps5wl_venus_prepare(512 * MIB, 8 * GIB, test_log));
    take(DONOR_S, DONOR_E);
    assert(!ps5wl_venus_register(0x99));
    assert(!ps5wl_gpu_budget_configure(409 * MIB, 8 * GIB + 512 * MIB, 512 * MIB));
    assert(!ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_POOL, 512 * MIB));
    size_t chunk0 = pool_capacity();
    struct ps5wl_venus_allocation a[4] = {{0}};
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;

    ps5wl_venus_set_ops(&ops);
    assert(!ps5wl_venus_alloc(400 * MIB, PS5WL_VENUS_GRANULE, &a[0]));            /* chunk 0 */
    unsigned sdk0 = sdk_allocs, rel0 = sdk_releases, maps0 = sdk_maps;

    /* 1. growth takes the arena's run: no SDK allocation, an SDK map of the donated offset, a core export, budget charged */
    assert(!ps5wl_venus_alloc(120 * MIB, PS5WL_VENUS_GRANULE, &a[1]));
    assert(arena_allocs == 1 && sdk_allocs == sdk0 && sdk_maps == maps0 + 1 && nruns == 1);
    assert(pool_capacity() == chunk0 + 128 * MIB && nexports == 1 && a[1].pool_handle == exports[0].handle);
    assert(runs[0].start >= DONOR_S && runs[0].start + (int64_t)runs[0].len <= DONOR_E);
    memset(a[1].address, 0x5a, a[1].span);
    ps5wl_venus_free(&a[1]);

    /* 2. trim: unmapped, handed back to the arena, NEVER released to the SDK; budget returned */
    assert(ps5wl_venus_trim(now + 40000, false) == 1);
    assert(arena_frees == 1 && nruns == 0 && sdk_releases == rel0 && pool_capacity() == chunk0 && nexports == 0);
    for (unsigned m = 0; m < 16; m++) assert(!amap[m].map);

    /* 3. the arena refuses (guest cannot lend): the SDK path serves the request, as before */
    arena_rc_next = ENOMEM;
    assert(!ps5wl_venus_alloc(120 * MIB, PS5WL_VENUS_GRANULE, &a[1]));
    assert(arena_allocs == 2 && sdk_allocs == sdk0 + 1 && nruns == 0);
    ps5wl_venus_free(&a[1]);
    rel0 = sdk_releases;
    assert(ps5wl_venus_trim(now + 99999999, true) == 1 && sdk_releases == rel0 + 1 && arena_frees == 1);   /* an SDK chunk goes back to the SDK */

    /* 4. a run that is not 2 MiB aligned is given back and not used */
    bad_dm_next = 1;
    sdk0 = sdk_allocs;
    assert(!ps5wl_venus_alloc(120 * MIB, PS5WL_VENUS_GRANULE, &a[1]));
    assert(arena_frees == 2 && nruns == 0 + 0 && sdk_allocs == sdk0 + 1);
    ps5wl_venus_free(&a[1]);
    assert(ps5wl_venus_trim(now + 99999999, true) == 1);

    /* 5. the core refuses the export: unmapped and given back to the arena, nothing released to the SDK, budget returned */
    fail_next_export = 1;
    rel0 = sdk_releases;
    unsigned fr0 = arena_frees, unm0 = sdk_unmaps;
    size_t live0 = pool_live();
    assert(ps5wl_venus_alloc(300 * MIB, PS5WL_VENUS_GRANULE, &a[2]) == -ENOMEM && !a[2].address);
    assert(arena_frees == fr0 + 1 && sdk_unmaps == unm0 + 1 && sdk_releases == rel0 && nruns == 0);
    assert(pool_live() == live0);

    /* 6. the ops are gone (HALT) before the final release: an arena chunk still goes to the arena, never to the SDK */
    assert(!ps5wl_venus_alloc(300 * MIB, PS5WL_VENUS_GRANULE, &a[3]));
    ps5wl_venus_free(&a[3]);
    assert(pool_capacity() > chunk0 && nruns == 1);
    ps5wl_venus_free(&a[0]);
    ps5wl_venus_set_ops(NULL);
    assert(!ps5wl_venus_unregister(0x99));
    nexports = 0;
    rel0 = sdk_releases; fr0 = arena_frees;
    assert(!ps5wl_venus_release(true));
    assert(arena_frees == fr0 + 1 && nruns == 0 && sdk_releases == rel0 + 1);        /* +1: chunk 0 itself is SDK memory */
    for (unsigned m = 0; m < 16; m++) assert(!amap[m].map);
    puts("ps5 Venus pool over the balloon arena: PASS");
    return 0;
}
