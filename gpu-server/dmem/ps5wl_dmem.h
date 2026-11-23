/* gpud direct-memory ARENA over the guest balloon (design: ~/lkl-kernel/docs/PS5_GPU_BALLOON.md).
 *
 * The GPU borrows 2 MiB windows of the guest's donated RAM (LKL_CTL_BALLOON GET), carves
 * allocations out of them at 16 KiB granularity and gives idle windows back (PUT). The library is
 * self-contained and host-testable: every backend operation goes through struct ps5wl_dmem_backend,
 * and it works in direct-memory OFFSETS (the `dmem` the caller maps with sceKernelMapDirectMemory),
 * never in virtual addresses.
 *
 * One arena per process (the API has no handle). Threads:
 *   - the ARENA thread (created by init) is the only caller of backend get/put/query; it waits only
 *     with pthread_cond_timedwait/pthread_cond_wait and sleeps when nothing is lent and nothing wanted;
 *   - alloc()/free() may be called from any thread, never call the backend (except the SDK fallback
 *     below) and never block longer than the timeout the caller passed.
 *
 * Contracts the backend must keep:
 *   - get(): `*nout` is the capacity of `out` on entry (>= PS5WL_DMEM_MAX_RUNS) and the number of
 *     runs on return; runs are {guest offset, len, pa} with off/len multiples of 2 MiB, ascending,
 *     never overlapping a window that is still lent. `pa` is the physical address of the first byte;
 *     a run that spans several windows is physically consecutive (the core coalesces only windows
 *     that are adjacent in guest offset AND physically). A partial grant (fewer bytes than asked,
 *     even zero runs) is an errno-0 result. -EAGAIN = refused now (floor/pressure), retried with a
 *     back-off; -ENOSYS = no balloon in this core (fallback to the SDK path while nothing is lent);
 *     -ENOENT = the epoch changed. Any other errno is a hard failure of that request.
 *   - put(): all-or-nothing; -EINVAL = some window is not lent (no side effect); -ENOENT = epoch changed.
 *   - every reply stores the current epoch through its `epoch` pointer; the arena pre-sets `*epoch`
 *     to the epoch it knows, so a backend that does not touch it never raises a false halt.
 *   - query(): fills epoch, reclaim_bytes (the core wants that much back, idle first), revoke runs
 *     (windows a pending guest deflate waits for) and deflate_wait_ms_max.
 *
 * Epoch change (any reply carries a different epoch, or -ENOENT): the arena HALTs. The window table is
 * dropped WITHOUT a PUT, the arena is dead (alloc -> -ENODEV, free -> -ENODEV and a no-op), and
 * cfg->on_epoch is called once from the arena thread (lock not held).
 */
#ifndef PS5WL_DMEM_H
#define PS5WL_DMEM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PS5WL_DMEM_WINDOW   (UINT64_C(2) << 20)   /* lend unit */
#define PS5WL_DMEM_GRANULE  (UINT64_C(16) << 10)  /* allocation unit */
#define PS5WL_DMEM_MAX_RUNS 64                    /* runs per backend call */

#define PS5WL_DMEM_GET_NO_RAISE 1u  /* get flag: hand out idle ballooned windows only, do not ask the guest to inflate */
#define PS5WL_DMEM_ALLOW_SPLIT  1u  /* alloc flag: may return up to max_runs runs when no single run fits */

struct ps5wl_dmem_run { uint64_t dmem; uint64_t len; };          /* a direct-memory OFFSET range */
struct ps5wl_dmem_win_run { uint64_t off, len, pa; };            /* guest-offset run of whole windows */
struct ps5wl_dmem_range { uint64_t off, len; };                  /* guest-offset range (revoke) */

struct ps5wl_dmem_query {
    uint64_t epoch;
    uint64_t reclaim_bytes;
    unsigned nrevoke;                                            /* out: entries of revoke[] */
    struct ps5wl_dmem_range revoke[PS5WL_DMEM_MAX_RUNS];
    unsigned deflate_wait_ms_max;
};

struct ps5wl_dmem_backend {
    int (*get)(void *cookie, uint64_t bytes, unsigned flags, unsigned timeout_ms,
               struct ps5wl_dmem_win_run *out, unsigned *nout, uint64_t *epoch);
    int (*put)(void *cookie, const struct ps5wl_dmem_win_run *runs, unsigned n, uint64_t *epoch);
    int (*query)(void *cookie, struct ps5wl_dmem_query *q);
    /* Fallback when get is NULL or the balloon answers -ENOSYS: today's SDK path, called from the
     * allocating/freeing thread, exactly one run per allocation. */
    int (*sdk_alloc)(void *cookie, uint64_t bytes, uint64_t align, uint64_t *dmem);
    int (*sdk_free)(void *cookie, uint64_t dmem, uint64_t bytes);
    void *cookie;
};

/* One donation extent, in guest-RAM order: dmem(off) = ext[j].phys + (off - sum(len before j)). */
struct ps5wl_dmem_ext { uint64_t phys; uint64_t len; };

struct ps5wl_dmem_config {
    uint64_t low_bytes;        /* refill when idle lent bytes < low (default 32 MiB) */
    uint64_t high_bytes;       /* ... via GET(high - idle) (default 128 MiB) */
    uint64_t reserve_bytes;    /* wholly idle bytes the trim keeps (default 64 MiB); the trim also never goes below low_bytes */
    unsigned trim_ms;          /* a wholly free window idle this long goes back (default 10000) */
    unsigned query_busy_ms;    /* QUERY period while anything is lent (default 250) */
    unsigned query_wanted_ms;  /* QUERY period while only something is wanted (default 1000) */
    unsigned get_timeout_ms;   /* timeout handed to every backend get (default 250) */
    unsigned retry_ms;         /* back-off after a failed/empty/partial get or failed put (default 100) */
    unsigned holdoff_ms;       /* no speculative (watermark) refill this long after a reclaim/revoke (default 2000) */
    unsigned get_flags;        /* flags of watermark-driven gets (default 0); demand-driven gets always use 0 */
    unsigned put_max_runs;     /* runs per backend put (default PS5WL_DMEM_MAX_RUNS, capped to it) */
    void (*on_epoch)(void *cookie);   /* optional, called once on halt, from the arena thread */
    void *on_epoch_cookie;
};

void ps5wl_dmem_config_default(struct ps5wl_dmem_config *cfg);

/* cfg NULL = defaults. Returns -EINVAL (bad extents: phys or non-last len not 2 MiB aligned, overlap,
 * empty; backend without get and sdk_alloc), -EBUSY (already initialised), -ENOMEM, or 0. Blocks until
 * the arena thread's first QUERY answered (mode decided). */
int ps5wl_dmem_init(const struct ps5wl_dmem_backend *be, const struct ps5wl_dmem_ext *ext, unsigned next,
                    const struct ps5wl_dmem_config *cfg);
/* Stops the arena thread, which first PUTs every wholly free window (unless dead). Allocations still
 * live are leaked (counted in stats.leaked_at_fini, never PUT). */
void ps5wl_dmem_fini(void);

/* Allocate `bytes` (multiple of 16 KiB) aligned to `align` (power of two, 16 KiB..2 MiB) as up to
 * max_runs runs (1 unless flags has PS5WL_DMEM_ALLOW_SPLIT and max_runs > 1). Never calls the backend
 * from here: it carves idle lent memory (oldest window first, best fit); if nothing fits it raises the
 * arena's refill for bytes + low and waits at most timeout_ms. 0, -EINVAL, -ENOMEM (cannot, or timeout),
 * -ENODEV (dead/not initialised). */
int ps5wl_dmem_alloc(uint64_t bytes, uint64_t align, unsigned flags, unsigned timeout_ms,
                     struct ps5wl_dmem_run *runs, unsigned max_runs, unsigned *nruns);
/* Give runs back. THE CALLER HAS UNMAPPED THEM (the PUT precondition). Granule-level: a run may be any
 * granule-aligned part of what alloc returned. -EINVAL (nothing is changed) if any granule is not
 * allocated, -ENODEV when dead. */
int ps5wl_dmem_free(const struct ps5wl_dmem_run *runs, unsigned nruns);

struct ps5wl_dmem_stats {
    uint64_t lent_bytes, used_bytes, idle_bytes, putting_bytes;  /* lent = used + idle + putting (+ revoked-free idle) */
    unsigned windows_lent, windows_putting;
    uint64_t gets, get_windows, get_failures, get_hard_failures, puts, put_windows, put_failures;
    uint64_t trim_windows, reclaim_windows, revoke_windows;     /* windows PUT per reason */
    uint64_t queries, query_failures;
    uint64_t revokes_seen, revokes_blocked, reclaim_requests, reclaim_short;
    uint64_t pa_mismatch, bad_runs, dup_windows, put_einval_dropped;
    uint64_t alloc_calls, alloc_waits, alloc_failures, split_allocs, free_calls, bad_frees;
    uint64_t fallback_sdk_bytes, leaked_at_fini, dropped_bytes;
    uint64_t epoch;
    uint64_t arena_passes;   /* arena thread loop iterations (idle arena = few) */
    unsigned deflate_wait_ms_max;
    int fallback;     /* 1: SDK mode */
    int dead;         /* 1: epoch halt */
};
void ps5wl_dmem_stats_get(struct ps5wl_dmem_stats *out);

#ifdef __cplusplus
}
#endif
#endif
