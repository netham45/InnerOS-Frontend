/* Native compositor/gpud admission policy; not a Linux guest ABI. */
#ifndef PS5WL_GPU_BUDGET_H
#define PS5WL_GPU_BUDGET_H

#include <stdint.h>
#include <stdbool.h>

enum ps5wl_gpu_budget_kind {
    PS5WL_GPU_BUDGET_RADV_BO = 1,
    PS5WL_GPU_BUDGET_VENUS_POOL,
    PS5WL_GPU_BUDGET_VENUS_SLICE,
    PS5WL_GPU_BUDGET_VIRGL_POOL,
    PS5WL_GPU_BUDGET_VIRGL_BACKING,
    PS5WL_GPU_BUDGET_VENUS_SHM,
    PS5WL_GPU_BUDGET_KIND_COUNT,
};

struct ps5wl_gpu_budget_snapshot {
    uint64_t flexible_delta_bytes;
    uint64_t flexible_baseline_bytes;
    uint64_t flexible_ceiling_bytes;
    uint64_t flexible_sample_bytes;
    uint64_t flexible_sample_live_bytes;
    uint64_t flexible_estimate_bytes;
    uint64_t flexible_sample_age_ticks;
    uint64_t rss_peak_bytes; /* observation only; never an admission input */
    uint64_t direct_reserve_bytes;
    uint64_t direct_free_at_limit_bytes;
    uint64_t direct_limit_bytes;
    uint64_t direct_live_bytes;
    uint64_t balloon_capacity_bytes; /* guest RAM the GPU balloon can still lend, on top of the SDK's direct memory (0: no balloon) */
    uint64_t balloon_in_use_bytes;   /* part of direct_live_bytes that lives in balloon memory, not in the SDK's */
    uint64_t live[PS5WL_GPU_BUDGET_KIND_COUNT];
    uint64_t refused[PS5WL_GPU_BUDGET_KIND_COUNT];
    bool flexible_sample_valid;
    bool flexible_sample_stale;
};

/* Configure before native GPU allocations. Direct capacity is initially
 * measured before Mesa; BOOT and the diagnostics worker refresh it from the
 * largest free physical run. tracked_at_query is the tracked direct live
 * immediately BEFORE the SDK query, so in-flight allocations are subtracted
 * from that result. A failed SDK query publishes zero free and denies all
 * further direct admissions until a successful sample. */
int ps5wl_gpu_budget_configure(uint64_t flexible_delta_bytes,
                               uint64_t direct_free_bytes,
                               uint64_t direct_reserve_bytes);
int ps5wl_gpu_budget_direct_free(uint64_t direct_free_bytes,
                                 uint64_t tracked_at_query);
/* The GPU balloon (guest RAM lent to the GPU): `capacity` is what it can lend in total, `in_use` the part of the direct live bytes that
 * already sits in it.  Direct admission is then live <= SDK limit + capacity, where the SDK limit covers only the live bytes that are
 * SDK memory (a balloon-backed byte does not raise the SDK's room).  (0, 0) = no balloon (the arena is dead or never started):
 * the budget is the SDK's alone. Any thread; the diagnostics tick refreshes it. */
void ps5wl_gpu_budget_set_balloon(uint64_t capacity, uint64_t in_use);
/* Capture tracked flexible live immediately before beginning a VMMAP query;
 * allocations that race the query are charged as post-sample deltas. */
uint64_t ps5wl_gpu_budget_flexible_live(void);
/* Publish on the diagnostics worker after a complete own-PID VMMAP traversal.
 * default + identified SHM virtual spans are flexible mappings; first valid
 * sample establishes the native baseline, not a charge against the window.
 * Invalid samples leave the previous result stale after initialization. */
void ps5wl_gpu_budget_flexible_sample(bool valid, uint64_t default_virtual,
                                      uint64_t shm_virtual, uint64_t tracked_before,
                                      uint64_t rss_peak_bytes);
/* Called on the 1 Hz Wayland diagnostics timer; does not query the kernel.
 * After 30 missed ticks since a valid sample the sample is flagged stale (observation only: flexible admission is
 * tracked live + request <= flexible_delta, see ps5wl_gpu_budget_reserve). */
void ps5wl_gpu_budget_tick(void);
/* Reserve before allocating, release after free or failed allocation. Pool
 * slices occupy already reserved physical memory and are not charged twice.
 * Flexible kinds (Venus SHM, virgl backing) are admitted while their own tracked live total stays within
 * flexible_delta; the VMMAP sample never refuses them. */
int ps5wl_gpu_budget_reserve(unsigned kind, uint64_t bytes);
void ps5wl_gpu_budget_release(unsigned kind, uint64_t bytes);
void ps5wl_gpu_budget_snapshot(struct ps5wl_gpu_budget_snapshot *out);

#endif
