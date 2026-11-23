/* Process-wide native GPU admission. SDK/VMMAP sampling stays off this path. */
#include "ps5wl_gpu_budget.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

#ifdef PS5WL_PS5
#include "ps5log.h"
/* RADV is a DSO: the symbol may be unavailable before it is loaded. */
extern void ps5wl_radv_memory_snapshot(uint64_t *, uint64_t *, uint64_t *)
    __attribute__((weak));
#endif

static pthread_mutex_t budget_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ps5wl_gpu_budget_snapshot budget;
static atomic_uint_fast64_t diagnostics_ticks;
static uint64_t sample_tick;
static bool configured;

static bool
is_direct(unsigned kind)
{
    return kind == PS5WL_GPU_BUDGET_RADV_BO ||
           kind == PS5WL_GPU_BUDGET_VENUS_POOL ||
           kind == PS5WL_GPU_BUDGET_VIRGL_POOL;
}

static bool
is_flexible(unsigned kind)
{
    return kind == PS5WL_GPU_BUDGET_VENUS_SHM ||
           kind == PS5WL_GPU_BUDGET_VIRGL_BACKING;
}

static uint64_t
flexible_live(void)
{
    return budget.live[PS5WL_GPU_BUDGET_VENUS_SHM] +
           budget.live[PS5WL_GPU_BUDGET_VIRGL_BACKING];
}

static void
update_flexible_estimate(void)
{
    uint64_t live = flexible_live();
    if (!budget.flexible_sample_valid) {
        budget.flexible_estimate_bytes = live;
        return;
    }
    uint64_t pending = live > budget.flexible_sample_live_bytes ?
        live - budget.flexible_sample_live_bytes : 0;
    budget.flexible_estimate_bytes =
        pending > UINT64_MAX - budget.flexible_sample_bytes ?
        UINT64_MAX : budget.flexible_sample_bytes + pending;
}

int
ps5wl_gpu_budget_configure(uint64_t flexible_delta_bytes,
                           uint64_t direct_free_bytes,
                           uint64_t direct_reserve_bytes)
{
    if (!flexible_delta_bytes || !direct_reserve_bytes ||
        direct_free_bytes <= direct_reserve_bytes)
        return EINVAL;
    pthread_mutex_lock(&budget_lock);
    if (configured) {
        pthread_mutex_unlock(&budget_lock);
        return EALREADY;
    }
    budget.flexible_delta_bytes = flexible_delta_bytes;
    budget.direct_reserve_bytes = direct_reserve_bytes;
    budget.direct_free_at_limit_bytes = direct_free_bytes;
    budget.direct_limit_bytes = direct_free_bytes - direct_reserve_bytes;
    configured = true;
    pthread_mutex_unlock(&budget_lock);
#ifdef PS5WL_PS5
    ps5log("gpud budget configured flexible_delta=%llu direct_free=%llu direct_reserve=%llu direct_limit=%llu",
           (unsigned long long)flexible_delta_bytes,
           (unsigned long long)direct_free_bytes,
           (unsigned long long)direct_reserve_bytes,
           (unsigned long long)(direct_free_bytes - direct_reserve_bytes));
#endif
    return 0;
}

int
ps5wl_gpu_budget_direct_free(uint64_t direct_free_bytes,
                             uint64_t tracked_at_query)
{
    pthread_mutex_lock(&budget_lock);
    if (!configured) {
        pthread_mutex_unlock(&budget_lock);
        return EINVAL;
    }
    /* bytes that live in the balloon are not SDK memory: they neither use the SDK's room nor widen it */
    uint64_t live = budget.direct_live_bytes > budget.balloon_in_use_bytes ?
        budget.direct_live_bytes - budget.balloon_in_use_bytes : 0;
    uint64_t reserve = budget.direct_reserve_bytes;
    uint64_t growth = live > tracked_at_query ? live - tracked_at_query : 0;
    uint64_t available = direct_free_bytes > growth ?
        direct_free_bytes - growth : 0;
    budget.direct_free_at_limit_bytes = available;
    /* Below the floor, or on a failed query (free=0), refuse every NEW
     * allocation. Never leave the previous sample's stale admission live. */
    int rc = 0;
    if (available <= reserve || live > UINT64_MAX - (available - reserve)) {
        budget.direct_limit_bytes = 0; /* Still closed after a BO is freed. */
        rc = available <= reserve ? ENOSPC : EOVERFLOW;
    } else {
        budget.direct_limit_bytes = live + available - reserve;
    }
    uint64_t limit = budget.direct_limit_bytes;
    pthread_mutex_unlock(&budget_lock);
#ifdef PS5WL_PS5
    ps5log("gpud budget direct-free sample=%llu growth_since_query=%llu available=%llu direct_live=%llu direct_reserve=%llu direct_limit=%llu rc=%d",
           (unsigned long long)direct_free_bytes, (unsigned long long)growth,
           (unsigned long long)available, (unsigned long long)live,
           (unsigned long long)reserve, (unsigned long long)limit, rc);
#else
    (void)limit;
#endif
    return rc;
}

void
ps5wl_gpu_budget_set_balloon(uint64_t capacity, uint64_t in_use)
{
    pthread_mutex_lock(&budget_lock);
    budget.balloon_capacity_bytes = capacity;
    budget.balloon_in_use_bytes = in_use > capacity ? capacity : in_use;
    pthread_mutex_unlock(&budget_lock);
}

uint64_t
ps5wl_gpu_budget_flexible_live(void)
{
    pthread_mutex_lock(&budget_lock);
    uint64_t live = flexible_live();
    pthread_mutex_unlock(&budget_lock);
    return live;
}

void
ps5wl_gpu_budget_flexible_sample(bool valid, uint64_t default_virtual,
                                  uint64_t shm_virtual, uint64_t tracked_before,
                                  uint64_t rss_peak_bytes)
{
    pthread_mutex_lock(&budget_lock);
    if (rss_peak_bytes > budget.rss_peak_bytes)
        budget.rss_peak_bytes = rss_peak_bytes;
    if (configured && valid && default_virtual <= UINT64_MAX - shm_virtual) {
        uint64_t total = default_virtual + shm_virtual;
        if (!budget.flexible_sample_valid) {
            /* Compositor idle mappings are a baseline, not a 409 MiB
             * charge. Pre-baseline tracked reservations already consume
             * their part of the window even if the first VMMAP includes
             * the mappings they created. */
            if (total > UINT64_MAX - budget.flexible_delta_bytes) {
                pthread_mutex_unlock(&budget_lock);
                return;
            }
            budget.flexible_baseline_bytes = total;
            budget.flexible_ceiling_bytes =
                total + budget.flexible_delta_bytes - tracked_before;
        }
        budget.flexible_sample_bytes = total;
        budget.flexible_sample_live_bytes = tracked_before;
        budget.flexible_sample_valid = true;
        budget.flexible_sample_stale = false;
        sample_tick = atomic_load_explicit(&diagnostics_ticks, memory_order_relaxed);
        budget.flexible_sample_age_ticks = 0;
        update_flexible_estimate();
    } else if (budget.flexible_sample_valid) {
        budget.flexible_sample_stale = true;
    }
    pthread_mutex_unlock(&budget_lock);
}

void
ps5wl_gpu_budget_tick(void)
{
    atomic_fetch_add_explicit(&diagnostics_ticks, 1, memory_order_relaxed);
}

int
ps5wl_gpu_budget_reserve(unsigned kind, uint64_t bytes)
{
    if (kind == 0 || kind >= PS5WL_GPU_BUDGET_KIND_COUNT || !bytes)
        return EINVAL;
    bool refused = false;
    const char *reason = NULL;
#ifdef PS5WL_PS5
    struct ps5wl_gpu_budget_snapshot refusal;
#endif
    pthread_mutex_lock(&budget_lock);
    if (budget.flexible_sample_valid) {
        budget.flexible_sample_age_ticks =
            atomic_load_explicit(&diagnostics_ticks, memory_order_relaxed) - sample_tick;
        if (budget.flexible_sample_age_ticks >= 30)
            budget.flexible_sample_stale = true;
    }
    if (!configured) {
        reason = "not-configured";
    } else if (budget.live[kind] > UINT64_MAX - bytes) {
        reason = "kind-overflow";
    } else if (kind == PS5WL_GPU_BUDGET_VENUS_SLICE) {
        if (budget.live[kind] > budget.live[PS5WL_GPU_BUDGET_VENUS_POOL] ||
            bytes > budget.live[PS5WL_GPU_BUDGET_VENUS_POOL] - budget.live[kind])
            reason = "pool-slice";
    } else if (is_direct(kind)) {
        /* SDK limit plus what the balloon can lend; the SDK's limit applies to the live bytes that are SDK memory */
        uint64_t limit = budget.direct_limit_bytes + budget.balloon_capacity_bytes;
        if (limit < budget.direct_limit_bytes) limit = UINT64_MAX;
        if (budget.direct_live_bytes > limit ||
            bytes > limit - budget.direct_live_bytes)
            reason = "direct-live";
    } else if (is_flexible(kind)) {
        /* The window bounds what THIS policy charges (Venus SHM, virgl backing): tracked live + the request against
         * the measured flexible delta.  The VMMAP sample is an observation, never an admission input: it also holds the
         * compositor's own heap and every mapping that outlives its clients (malloc arenas, caches), so after a heavy
         * client died it sat above baseline + delta with nothing charged and refused every new Venus blob, even the
         * 144 KiB ring of vkCreateInstance.  A mapping the system really cannot back fails in vkr and is reported as
         * out-of-memory for that allocation only. */
        uint64_t live = flexible_live();
        if (live > budget.flexible_delta_bytes ||
            bytes > budget.flexible_delta_bytes - live)
            reason = "flexible-window";
    }
    refused = reason != NULL;
    if (refused) {
        ++budget.refused[kind];
#ifdef PS5WL_PS5
        refusal = budget;
#endif
    } else {
        budget.live[kind] += bytes;
        if (is_direct(kind)) budget.direct_live_bytes += bytes;
        if (is_flexible(kind)) update_flexible_estimate();
    }
    pthread_mutex_unlock(&budget_lock);
#ifdef PS5WL_PS5
    if (refused && !(refusal.refused[kind] & (refusal.refused[kind] - 1))) {
        uint64_t bo_total = 0, bo_vram = 0, bo_gtt = 0;
        bool bo_available = ps5wl_radv_memory_snapshot != NULL;
        if (bo_available)
            ps5wl_radv_memory_snapshot(&bo_total, &bo_vram, &bo_gtt);
        ps5log("gpud budget refuse reason=%s kind=%u bytes=%llu flexible_sample=%llu flexible_baseline=%llu flexible_ceiling=%llu flexible_estimate=%llu flexible_sample_valid=%u flexible_sample_stale=%u flexible_sample_age_ticks=%llu flexible_shm=%llu flexible_backing=%llu direct_live=%llu direct_limit=%llu direct_free=%llu direct_reserve=%llu radv_live=%llu venus_pool=%llu venus_slice=%llu virgl_pool=%llu radv_snapshot=%s radv_bo_total=%llu radv_bo_vram=%llu radv_bo_gtt=%llu rss_peak_observation=%llu refused=%llu",
               reason, kind, (unsigned long long)bytes,
               (unsigned long long)refusal.flexible_sample_bytes,
               (unsigned long long)refusal.flexible_baseline_bytes,
               (unsigned long long)refusal.flexible_ceiling_bytes,
               (unsigned long long)refusal.flexible_estimate_bytes,
               refusal.flexible_sample_valid, refusal.flexible_sample_stale,
               (unsigned long long)refusal.flexible_sample_age_ticks,
               (unsigned long long)refusal.live[PS5WL_GPU_BUDGET_VENUS_SHM],
               (unsigned long long)refusal.live[PS5WL_GPU_BUDGET_VIRGL_BACKING],
               (unsigned long long)refusal.direct_live_bytes,
               (unsigned long long)refusal.direct_limit_bytes,
               (unsigned long long)refusal.direct_free_at_limit_bytes,
               (unsigned long long)refusal.direct_reserve_bytes,
               (unsigned long long)refusal.live[PS5WL_GPU_BUDGET_RADV_BO],
               (unsigned long long)refusal.live[PS5WL_GPU_BUDGET_VENUS_POOL],
               (unsigned long long)refusal.live[PS5WL_GPU_BUDGET_VENUS_SLICE],
               (unsigned long long)refusal.live[PS5WL_GPU_BUDGET_VIRGL_POOL],
               bo_available ? "available" : "unavailable",
               (unsigned long long)bo_total, (unsigned long long)bo_vram,
               (unsigned long long)bo_gtt,
               (unsigned long long)refusal.rss_peak_bytes,
               (unsigned long long)refusal.refused[kind]);
    }
#endif
    return refused ? ENOMEM : 0;
}

void
ps5wl_gpu_budget_release(unsigned kind, uint64_t bytes)
{
    if (kind == 0 || kind >= PS5WL_GPU_BUDGET_KIND_COUNT || !bytes) return;
    pthread_mutex_lock(&budget_lock);
    bool invalid = budget.live[kind] < bytes ||
                   (is_direct(kind) && budget.direct_live_bytes < bytes) ||
                   /* the pool that remains must still cover every live slice: a grown chunk can be given back while slices
                    * live in the others, never capacity that slices occupy */
                   (kind == PS5WL_GPU_BUDGET_VENUS_POOL &&
                    budget.live[PS5WL_GPU_BUDGET_VENUS_POOL] - bytes <
                    budget.live[PS5WL_GPU_BUDGET_VENUS_SLICE]);
    if (!invalid) {
        budget.live[kind] -= bytes;
        if (is_direct(kind)) budget.direct_live_bytes -= bytes;
        if (is_flexible(kind)) update_flexible_estimate();
    }
    pthread_mutex_unlock(&budget_lock);
#ifdef PS5WL_PS5
    if (invalid)
        ps5log("gpud budget release refused: accounting violation kind=%u bytes=%llu",
               kind, (unsigned long long)bytes);
#else
    (void)invalid;
#endif
}

void
ps5wl_gpu_budget_snapshot(struct ps5wl_gpu_budget_snapshot *out)
{
    if (!out) return;
    pthread_mutex_lock(&budget_lock);
    *out = budget;
    if (budget.flexible_sample_valid) {
        out->flexible_sample_age_ticks =
            atomic_load_explicit(&diagnostics_ticks, memory_order_relaxed) - sample_tick;
        out->flexible_sample_stale |= out->flexible_sample_age_ticks >= 30;
    }
    pthread_mutex_unlock(&budget_lock);
}
