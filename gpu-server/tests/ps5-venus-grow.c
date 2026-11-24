/* Host test of the Venus direct pool's on-demand growth and trimming (vtest/ps5_venus_pool.h) against a fake SDK with a real
 * physical-range model: allocations occupy ranges, queries report the largest free run, a stand-in for RADV occupies low/high ranges.
 * cc -std=c11 -Wall -Wextra -Werror -pthread -D_POSIX_C_SOURCE=200809L -Igpu-server/include gpu-server/tests/ps5-venus-grow.c -o build/venus-grow && build/venus-grow */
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
static pthread_t controller;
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
    return -1;
}
int32_t sceKernelMunmap(void *address, size_t bytes)
{
    (void)bytes;
    sdk_unmaps++;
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
static size_t direct_live(void) { struct ps5wl_gpu_budget_snapshot sn; ps5wl_gpu_budget_snapshot(&sn); return (size_t)sn.direct_live_bytes; }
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
static const struct ps5wl_venus_ops ops = { export_range, release_range, NULL, NULL };

static size_t pool_capacity(void) { size_t l, f; assert(!ps5wl_venus_capacity(&l, &f)); return l; }
static size_t pool_free(void) { size_t l, f; assert(!ps5wl_venus_capacity(&l, &f)); return f; }

static void *worker(void *arg)
{
    size_t id = (uintptr_t)arg;
    for (unsigned i = 0; i < 40; i++) {
        struct ps5wl_venus_allocation a = {0};
        size_t sz = (id % 2 ? 90 : 20) * MIB + i * 16384;
        int rc = ps5wl_venus_alloc(sz, PS5WL_VENUS_GRANULE, &a);
        if (rc) { assert(rc == -ENOMEM); continue; }
        *(volatile char *)a.address = 1;
        *((volatile char *)a.address + a.span - 1) = 1;
        ps5wl_venus_free(&a);
    }
    return NULL;
}

int main(void)
{
    controller = pthread_self();
    /* guest donor [1,9) GiB; RADV holds [0.5,0.75) GiB low and a high block; Venus pool 512 MiB at the top */
    take(0, 256 * (int64_t)MIB);                      /* low memory in use by RADV: 768 MiB free below 1 GiB */
    assert(!ps5wl_venus_prepare(512 * MIB, 8 * GIB, test_log));
    take(1 * (int64_t)GIB, 9 * (int64_t)GIB);        /* the guest donation follows the pool reservation, as in the compositor */
    assert(!ps5wl_venus_register(0x99));
    /* console with 8 GiB of admissible direct memory behind a 512 MiB RADV reserve; RADV already holds 6 GiB, leaving the pool a
     * 2 GiB budget in total (pool 512 MiB included) */
    assert(!ps5wl_gpu_budget_configure(409 * MIB, 8 * GIB + 512 * MIB, 512 * MIB));
    assert(!ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_POOL, 512 * MIB));   /* the pool's own charge, as the compositor does */
    radv_take(6 * GIB);
    size_t chunk0 = pool_capacity();
    assert(chunk0 == 512 * MIB);

    /* 1. without ops the pool is fixed */
    struct ps5wl_venus_allocation big[8] = {{0}};
    assert(!ps5wl_venus_alloc(400 * MIB, PS5WL_VENUS_GRANULE, &big[0]));
    assert(ps5wl_venus_alloc(120 * MIB, PS5WL_VENUS_GRANULE, &big[1]) == -ENOMEM && pool_capacity() == chunk0);

    /* 2. with ops it grows: 120 MiB does not fit the 112 MiB left, a chunk is added from the high run below chunk 0 */
    ps5wl_venus_set_ops(&ops);
    unsigned allocs0 = sdk_allocs, mprotects0 = sdk_mprotects;
    assert(!ps5wl_venus_alloc(120 * MIB, PS5WL_VENUS_GRANULE, &big[1]));
    assert(sdk_allocs == allocs0 + 1 && grew_logs == 1 && pool_capacity() == chunk0 + 128 * MIB);
    assert(big[1].pool_handle != 0x99 && big[1].pool_handle == exports[0].handle);
    assert(pool_live() == 512 * MIB + 128 * MIB);
    assert(sdk_mprotects == mprotects0 + 1);   /* the grown chunk took GPU access once for its whole mapping; allocations inside it grant nothing */
    memset(big[1].address, 0x5a, big[1].span);
    /* the new chunk sits directly below chunk 0 inside the high run, never inside the guest's [1,9) GiB */
    assert(occ[nocc - 1].end == TOTAL - 512 * (int64_t)MIB && occ[nocc - 1].start >= 9 * (int64_t)GIB);
    /* a request that fits an existing chunk does not grow */
    assert(!ps5wl_venus_alloc(90 * MIB, PS5WL_VENUS_GRANULE, &big[2]) && grew_logs == 1 && big[2].pool_handle == 0x99);
    /* several large ones: growth in 128 MiB steps, request size honoured when larger */
    assert(!ps5wl_venus_alloc(300 * MIB, PS5WL_VENUS_GRANULE, &big[3]) && pool_capacity() >= chunk0 + 128 * MIB + 300 * MIB);
    assert(big[3].span == 300 * MIB && big[3].address && (uintptr_t)big[3].address % PS5WL_VENUS_GRANULE == 0);

    /* 3. free reverses nothing by itself (idle chunks stay until trim) and frees by chunk-qualified identity */
    ps5wl_venus_free(&big[1]);
    ps5wl_venus_free(&big[3]);
    assert(!big[1].address && !big[3].address);
    size_t cap_full = pool_capacity();
    assert(ps5wl_venus_trim(1000, false) == 0 && pool_capacity() == cap_full);                         /* idle clock just started */
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
    assert(ps5wl_venus_trim(now + 5000, false) == 0);                                                  /* < 10 s idle */
    /* a guest mapping that still reaches a chunk defers the trim */
    busy_slots = 2;
    assert(ps5wl_venus_trim(now + 20000, false) == 0 && deferred_logs >= 1 && pool_capacity() == cap_full);
    busy_slots = 0;
    unsigned rel0 = sdk_releases;
    int n = ps5wl_venus_trim(now + 40000, false);
    assert(n == 2 && sdk_releases == rel0 + 2 && trimmed_logs == 2);
    assert(pool_capacity() == chunk0 && nexports == 0 && pool_live() == 512 * MIB);
    assert(nocc == 3);                                                                                 /* low RADV memory, chunk 0, donor */
    /* chunk 0 is never trimmed, even forced */
    ps5wl_venus_free(&big[0]); ps5wl_venus_free(&big[2]);
    assert(ps5wl_venus_trim(now + 99999999, true) == 0 && pool_capacity() == chunk0);

    /* 4. refusals leave nothing behind: budget, SDK, export, no site */
    radv_take(2 * GIB - 512 * MIB - 100 * MIB);                              /* RADV leaves 100 MiB: cannot pay a 128 MiB chunk ... */
    struct ps5wl_venus_allocation x = {0};
    assert(!ps5wl_venus_alloc(600 * MIB, PS5WL_VENUS_GRANULE, &x) == 0);   /* needs 600 + > chunk0 */
    assert(refused_logs >= 1 && pool_live() == 512 * MIB && nocc == 3);
    radv_give(2 * GIB - 512 * MIB - 100 * MIB);
    fail_next_alloc = 1;
    assert(ps5wl_venus_alloc(600 * MIB, PS5WL_VENUS_GRANULE, &x) == -ENOMEM && pool_live() == 512 * MIB && nocc == 3);
    fail_next_export = 1;
    unsigned unm = sdk_unmaps;
    assert(ps5wl_venus_alloc(600 * MIB, PS5WL_VENUS_GRANULE, &x) == -ENOMEM && pool_live() == 512 * MIB && nocc == 3 &&
           sdk_unmaps == unm + 1 && nexports == 0);
    /* the SDK is the final judge: RADV took the whole high run and the low range above the floor cannot hold it -> clean refusal */
    take(9 * (int64_t)GIB, TOTAL - 512 * (int64_t)MIB);
    unsigned radv_slot = nocc - 1;
    assert(ps5wl_venus_alloc(600 * MIB, PS5WL_VENUS_GRANULE, &x) == -ENOMEM && pool_live() == 512 * MIB && nocc == 4);
    assert(!big[0].address && !x.address);
    /* RADV gives its memory back: the same request now succeeds (capacity is whatever the console has) */
    occ[radv_slot] = occ[--nocc];
    assert(!ps5wl_venus_alloc(600 * MIB, PS5WL_VENUS_GRANULE, &x) && x.span == 600 * MIB);
    assert(x.address && pool_live() > 512 * MIB);
    memset(x.address, 0xa5, x.span);
    ps5wl_venus_free(&x);
    assert(ps5wl_venus_trim(now + 99999999, true) == 1 && pool_live() == 512 * MIB && pool_capacity() == chunk0);

    /* 5. growth stops where the console's direct memory ends: the high run holds chunk 0 + two 900 MiB chunks, the third request
     * is refused cleanly (the donor [1,9) GiB is never touched); the pool never exceeds the core's LKL_DMEMPOOL_MAX_BYTES */
    radv_give(6 * GIB);
    struct ps5wl_venus_allocation hold[4] = {{0}};
    size_t got = 0;
    for (unsigned i = 0; i < 4; i++) {
        if (ps5wl_venus_alloc(900 * MIB, PS5WL_VENUS_GRANULE, &hold[i])) break;
        got++;
    }
    if (getenv("VTRACE")) fprintf(stderr, "got=%zu cap=%zu live=%zu chunk0=%zu\n", got, pool_capacity(), pool_live(), chunk0);
    assert(got == 2 && pool_capacity() <= PS5WL_VENUS_MAX_TOTAL && pool_live() == pool_capacity());
    for (unsigned i = 0; i < 4; i++) ps5wl_venus_free(&hold[i]);
    assert(ps5wl_venus_trim(now + 99999999, true) >= 1 && pool_capacity() == chunk0);
    radv_take(6 * GIB);

    /* 5b. RADV coexistence: RADV BOs and pool chunks draw on ONE direct limit.  Room for a 128 MiB chunk exists; RADV takes it
     * first, the pool refuses (and keeps serving what it has); RADV gives it back and the pool grows again. */
    {
        struct ps5wl_venus_allocation y = {0};
        struct ps5wl_gpu_budget_snapshot sn;
        ps5wl_gpu_budget_snapshot(&sn);
        size_t room = (size_t)(sn.direct_limit_bytes - sn.direct_live_bytes);
        assert(room == 2 * GIB - 512 * MIB);
        radv_take(room);
        assert(ps5wl_venus_alloc(600 * MIB, PS5WL_VENUS_GRANULE, &y) == -ENOMEM && pool_capacity() == chunk0 && !y.address);
        assert(!ps5wl_venus_alloc(100 * MIB, PS5WL_VENUS_GRANULE, &x));          /* chunk 0 still serves */
        ps5wl_venus_free(&x);
        radv_give(room);
        assert(!ps5wl_venus_alloc(600 * MIB, PS5WL_VENUS_GRANULE, &y) && pool_capacity() > chunk0);
        assert(direct_live() == 6 * GIB + pool_live());
        /* slices live in chunk 0 while a grown chunk is given back: the remaining pool still covers them */
        assert(!ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_SLICE, 300 * MIB));
        ps5wl_venus_free(&y);
        assert(ps5wl_venus_trim(now + 99999999, true) == 1 && pool_live() == 512 * MIB);   /* no accounting violation */
        ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SLICE, 300 * MIB);
        /* slices that need the grown capacity pin it: the budget refuses to give back capacity they occupy */
        assert(!ps5wl_venus_alloc(600 * MIB, PS5WL_VENUS_GRANULE, &y));
        assert(!ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_SLICE, 600 * MIB));
        ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SLICE, 600 * MIB);
        ps5wl_venus_free(&y);
        assert(ps5wl_venus_trim(now + 99999999, true) == 1 && pool_live() == 512 * MIB);
    }

    /* 6. concurrent growth: eight workers allocating 20 or 90 MiB blocks; whatever grew is consistent and all returns */
    pthread_t th[8];
    for (uintptr_t t = 0; t < 8; t++) assert(!pthread_create(&th[t], NULL, worker, (void *)t));
    for (unsigned t = 0; t < 8; t++) assert(!pthread_join(th[t], NULL));
    assert(pool_free() == pool_capacity());
    ps5wl_venus_trim(now + 99999999, true);
    assert(pool_capacity() == chunk0 && pool_live() == 512 * MIB && nexports == 0);

    /* 7. teardown: a grown chunk that is still held at HALT is returned by release() (the core dropped its export) */
    assert(!ps5wl_venus_alloc(700 * MIB, PS5WL_VENUS_GRANULE, &x));
    assert(pool_capacity() > chunk0);
    ps5wl_venus_free(&x);
    assert(ps5wl_venus_release(true) == -EBUSY);                       /* export of chunk 0 still registered */
    assert(!ps5wl_venus_unregister(0x99));
    nexports = 0;                                                       /* HALT drops every core export */
    assert(!ps5wl_venus_release(true));
    assert(nocc == 2 && pool_live() == 512 * MIB);   /* the pool's own initial charge is the compositor's to release */   /* RADV's low memory and the donor remain; every pool chunk is back */
    puts("ps5 Venus pool growth/trim: PASS");
    return 0;
}
