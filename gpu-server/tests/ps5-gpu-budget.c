/* Native policy test; the renderer/SDK allocations follow these admissions. */
#include "ps5wl_gpu_budget.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#define MIB (UINT64_C(1) << 20)

static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_changed = PTHREAD_COND_INITIALIZER;
static pthread_cond_t worker_release = PTHREAD_COND_INITIALIZER;
static unsigned ready, completed;
static bool release_workers;

static void *burst(void *arg)
{
    (void)arg;
    int rc = ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_SHM, 128 * MIB);
    pthread_mutex_lock(&gate);
    if (!rc) ++ready;
    else assert(rc == ENOMEM);
    ++completed;
    pthread_cond_signal(&gate_changed);
    while (!release_workers)
        pthread_cond_wait(&worker_release, &gate);
    pthread_mutex_unlock(&gate);
    if (!rc) ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SHM, 128 * MIB);
    return NULL;
}

int main(void)
{
    /* Provisional pre-donation free and a fixed system reserve. Native BOOT
     * admits direct allocations before any own-VMMAP baseline is available. */
    assert(ps5wl_gpu_budget_configure(409 * MIB, 12 * 1024 * MIB, 512 * MIB) == 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_POOL, 512 * MIB) == 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VIRGL_POOL, 256 * MIB) == 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_SLICE, 512 * MIB) == 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_SLICE, 1) == ENOMEM);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VIRGL_BACKING, 128 * MIB) == 0);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VIRGL_BACKING, 128 * MIB);
    /* A failed first worker sample must not prevent native BOOT; pre-sample
     * tracked flexible allocations still cannot exceed 409 MiB. */
    ps5wl_gpu_budget_flexible_sample(false, 0, 0, 0, 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_SHM, 409 * MIB) == 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VIRGL_BACKING, 1) == ENOMEM);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SHM, 409 * MIB);

    /* P's actual direct live AT donation is 949,469,184 B, then its SDK
     * largest-free query returns 2,684,354,560 B. Model this order, not a
     * later idle baseline: a synthetic later idle sample could hide an early
     * cap that falsely refuses GravityMark's measured 221,069,312 B request. */
    const uint64_t donor_live = UINT64_C(949469184);
    const uint64_t radv_initial = donor_live - 768 * MIB;
    const uint64_t radv_residual = UINT64_C(1833123840) - 768 * MIB;
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, radv_initial) == 0);
    assert(ps5wl_gpu_budget_direct_free(UINT64_C(2684354560), donor_live) == 0);
    /* 512 MiB largest-free physical floor leaves 2048 MiB initial growth;
     * Sony's VideoOut and core need no further per-frame direct allocations.
     * No partially granted BO or high-water-RSS decision is acceptable. */
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, 2100 * MIB) == ENOMEM);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, 2048 * MIB) == 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, 1) == ENOMEM);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_RADV_BO, 2048 * MIB);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO,
                                    radv_residual - radv_initial) == 0);
    ps5wl_gpu_budget_flexible_sample(true, UINT64_C(546439168), 20 * MIB,
                                     ps5wl_gpu_budget_flexible_live(),
                                     UINT64_C(2616098816));
    struct ps5wl_gpu_budget_snapshot snapshot = {0};
    ps5wl_gpu_budget_snapshot(&snapshot);
    assert(snapshot.flexible_baseline_bytes == UINT64_C(546439168) + 20 * MIB);
    assert(snapshot.flexible_ceiling_bytes ==
           UINT64_C(546439168) + (20 + 409) * MIB);
    assert(snapshot.rss_peak_bytes == UINT64_C(2616098816));
    assert(snapshot.direct_limit_bytes == donor_live + UINT64_C(2684354560) - 512 * MIB);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, UINT64_C(221069312)) == 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, 1400 * MIB) == ENOMEM);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_RADV_BO, UINT64_C(221069312));
    /* Actual first Q refusal had 1,971,978,240 B SDK largest-free. Refresh
     * against that physical measurement, not a fixed boot-time cap. */
    const uint64_t refusal_live = UINT64_C(2156707840);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO,
                                    refusal_live - (radv_residual + 768 * MIB)) == 0);
    assert(ps5wl_gpu_budget_direct_free(UINT64_C(1971978240), refusal_live) == 0);
    ps5wl_gpu_budget_snapshot(&snapshot);
    assert(snapshot.direct_limit_bytes == refusal_live + UINT64_C(1971978240) - 512 * MIB);
    const uint64_t physical_growth = UINT64_C(1971978240) - 512 * MIB;
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, physical_growth) == 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, 1) == ENOMEM);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_RADV_BO, physical_growth);
    /* A query racing a 128 MiB BO allocation must subtract that growth. */
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, 128 * MIB) == 0);
    assert(ps5wl_gpu_budget_direct_free(UINT64_C(1971978240), refusal_live) == 0);
    ps5wl_gpu_budget_snapshot(&snapshot);
    assert(snapshot.direct_limit_bytes == refusal_live + UINT64_C(1971978240) - 512 * MIB);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, physical_growth - 128 * MIB) == 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, 1) == ENOMEM);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_RADV_BO, physical_growth - 128 * MIB);
    assert(ps5wl_gpu_budget_direct_free(0, refusal_live + 128 * MIB) == ENOSPC);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_RADV_BO, 128 * MIB);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, 1) == ENOMEM);
    assert(ps5wl_gpu_budget_direct_free(UINT64_C(1971978240), refusal_live) == 0);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_RADV_BO, refusal_live - 768 * MIB);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SLICE, 512 * MIB);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_POOL, 512 * MIB);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VIRGL_POOL, 256 * MIB);
    /* A reservation racing sysctl must not vanish into the VMMAP result:
     * publish tracked live captured before starting the map traversal. */
    const uint64_t tracked_before = ps5wl_gpu_budget_flexible_live();
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_SHM, 300 * MIB) == 0);
    ps5wl_gpu_budget_flexible_sample(true, UINT64_C(546439168), 20 * MIB,
                                     tracked_before, 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VIRGL_BACKING, 110 * MIB) == ENOMEM);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SHM, 300 * MIB);
    ps5wl_gpu_budget_flexible_sample(true, UINT64_C(546439168), 20 * MIB,
                                     ps5wl_gpu_budget_flexible_live(), 0);

    /* A heavy client died (Superposition): the compositor's VMMAP sample sits far above baseline + window with nothing
     * charged.  The next Venus instance's 144 KiB ring blob, and a normal batch of blobs, must still be admitted; the window
     * still bounds what is charged. */
    ps5wl_gpu_budget_flexible_sample(true, UINT64_C(546439168) + 600 * MIB, 20 * MIB,
                                     ps5wl_gpu_budget_flexible_live(), 0);
    for (unsigned stale = 0; stale < 40; ++stale) ps5wl_gpu_budget_tick();
    ps5wl_gpu_budget_snapshot(&snapshot);
    assert(snapshot.flexible_estimate_bytes > snapshot.flexible_ceiling_bytes && snapshot.flexible_sample_stale);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_SHM, 147456) == 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_SHM, 300 * MIB) == 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_SHM, 110 * MIB) == ENOMEM);   /* the window still bounds charges */
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SHM, 300 * MIB);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SHM, 147456);
    ps5wl_gpu_budget_flexible_sample(true, UINT64_C(546439168), 20 * MIB,
                                     ps5wl_gpu_budget_flexible_live(), 0);

    /* A first idle default_virtual over 500 MiB cannot consume the flexible
     * window. The next VMMAP or tracked post-sample anon/SHM growth can. */
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_SHM, 400 * MIB) == 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VIRGL_BACKING, 10 * MIB) == ENOMEM);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SHM, 400 * MIB);
    ps5wl_gpu_budget_flexible_sample(true, UINT64_C(546439168) + 408 * MIB,
                                     20 * MIB, ps5wl_gpu_budget_flexible_live(),
                                     4 * 1024 * MIB);
    /* untracked VMMAP growth is observed, never charged to a reservation */
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_SHM, 2 * MIB) == 0);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SHM, 2 * MIB);
    ps5wl_gpu_budget_flexible_sample(true, UINT64_C(546439168), 20 * MIB,
                                     ps5wl_gpu_budget_flexible_live(), 4 * 1024 * MIB);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_SHM, 409 * MIB) == 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_SHM, 1) == ENOMEM);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SHM, 409 * MIB);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_SHM, 1) == 0);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SHM, 1);

    /* A failed or missing VMMAP sample (diagnostics worker stalled, 30 missed ticks) only flags the observation stale:
     * flexible admission depends on charged bytes alone and never fails closed on the sampler. */
    ps5wl_gpu_budget_flexible_sample(false, 0, 0, 0, 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_SHM, 1) == 0);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SHM, 1);
    ps5wl_gpu_budget_flexible_sample(true, UINT64_C(546439168), 20 * MIB, 0, 0);
    for (unsigned i = 0; i < 30; ++i) ps5wl_gpu_budget_tick();
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_SHM, 1) == 0);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SHM, 1);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, 1) == 0);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_RADV_BO, 1);
    ps5wl_gpu_budget_flexible_sample(true, UINT64_C(546439168), 20 * MIB, 0, 0);

    /* Forty competing native allocations can retain only 3 x 128 MiB under
     * the 409 MiB flexible growth window; every other worker sees ENOMEM. */
    enum { N = 40 };
    pthread_t threads[N];
    for (unsigned i = 0; i < N; ++i)
        assert(pthread_create(&threads[i], NULL, burst, NULL) == 0);
    pthread_mutex_lock(&gate);
    while (completed != N)
        pthread_cond_wait(&gate_changed, &gate);
    assert(ready == 3);
    release_workers = true;
    pthread_cond_broadcast(&worker_release);
    pthread_mutex_unlock(&gate);
    for (unsigned i = 0; i < N; ++i) assert(pthread_join(threads[i], NULL) == 0);
    for (unsigned i = 0; i < 1000; ++i) {
        assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_SHM, 32 * MIB) == 0);
        ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SHM, 32 * MIB);
    }
    ps5wl_gpu_budget_snapshot(&snapshot);
    assert(snapshot.rss_peak_bytes == 4 * 1024 * MIB);
    assert(snapshot.direct_live_bytes == 0);
    assert(snapshot.flexible_estimate_bytes == UINT64_C(546439168) + 20 * MIB);
    for (unsigned kind = 1; kind < PS5WL_GPU_BUDGET_KIND_COUNT; ++kind)
        assert(snapshot.live[kind] == 0);
    assert(snapshot.refused[PS5WL_GPU_BUDGET_VENUS_SHM] >= N - 3);

    /* The GPU balloon widens the direct admission by what it can lend, and balloon-backed live bytes do not count against the SDK's room.
     * SDK: 2 GiB free above a 512 MiB reserve -> limit 1536 MiB (nothing live). */
    assert(ps5wl_gpu_budget_direct_free(2048 * MIB, 0) == 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, 1600 * MIB) == ENOMEM);        /* no balloon: the SDK alone */
    ps5wl_gpu_budget_set_balloon(4096 * MIB, 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, 1600 * MIB) == 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, 4096 * MIB + 1536 * MIB - 1600 * MIB) == 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, 1) == ENOMEM);                  /* SDK limit + balloon capacity */
    ps5wl_gpu_budget_snapshot(&snapshot);
    assert(snapshot.balloon_capacity_bytes == 4096 * MIB && snapshot.direct_live_bytes == 4096 * MIB + 1536 * MIB);
    /* a re-sample while 4096 MiB of the live bytes sit in the balloon: the SDK room is what the SDK has left, not widened by them */
    ps5wl_gpu_budget_set_balloon(4096 * MIB, 4096 * MIB);
    assert(ps5wl_gpu_budget_direct_free(512 * MIB, 4096 * MIB + 1536 * MIB) == ENOSPC);       /* the SDK is at its reserve */
    ps5wl_gpu_budget_snapshot(&snapshot);
    assert(snapshot.direct_limit_bytes == 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, 1) == ENOMEM);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_RADV_BO, 1536 * MIB);
    ps5wl_gpu_budget_set_balloon(4096 * MIB, 3072 * MIB);
    assert(ps5wl_gpu_budget_direct_free(2048 * MIB, 4096 * MIB) == 0);
    ps5wl_gpu_budget_snapshot(&snapshot);
    assert(snapshot.direct_limit_bytes == 1024 * MIB + 1536 * MIB);                         /* the 1024 MiB of SDK live bytes, not all 4096 */
    ps5wl_gpu_budget_set_balloon(UINT64_MAX, 0);                                            /* a capacity that would wrap the sum */
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, 1) == 0);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_RADV_BO, 1);
    /* in_use is clamped to the capacity; a dead balloon (0, 0) returns to the SDK alone */
    ps5wl_gpu_budget_set_balloon(100 * MIB, 500 * MIB);
    ps5wl_gpu_budget_snapshot(&snapshot);
    assert(snapshot.balloon_in_use_bytes == 100 * MIB);
    ps5wl_gpu_budget_set_balloon(0, 0);
    assert(ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_RADV_BO, 2000 * MIB) == ENOMEM);
    ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_RADV_BO, 4096 * MIB);
    ps5wl_gpu_budget_snapshot(&snapshot);
    assert(snapshot.direct_live_bytes == 0);
    return 0;
}
