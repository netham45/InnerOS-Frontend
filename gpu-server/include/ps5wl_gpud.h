#ifndef PS5WL_GPUD_H
#define PS5WL_GPUD_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PS5WL_GPUD_VTEST_PATH "/system_tmp/ps5wl-gpu-0"
#define PS5WL_GPUD_RENDER_PATH "/system_tmp/ps5wl-gpu-lkl"
struct ps5wl_gpud_config {
    const char *vtest_path, *render_path;
    uint64_t host_bytes_per_ctx, device_bytes_per_ctx;
    unsigned max_ctx;
};
/* Best-effort, nonblocking compositor summary of this process's GPU memory.
 * A busy GPUD lock returns -EBUSY without writing *out. Venus imported SHM
 * aliases overlap their owners physically but each distinct mapping can
 * consume a separate portion of the process's flexible VA budget.
 * mirror_shm_live and mirror_shadow_anon_live are only SHM-route HOST3D
 * mirrors; direct-pool mirror pages appear in mirror_pool_live instead. */
struct ps5wl_gpud_memory_usage {
    uint64_t anon_live, mirror_shm_live, mirror_shadow_anon_live, mirror_pool_live;
    uint64_t venus_host_charged, venus_owned_shm_mapped, venus_imported_shm_mapped;
    uint64_t pool_live, pool_bytes, backing_live, virgl_pool_quarantined;
    uint64_t virgl_contexts_created, virgl_contexts_destroyed, virgl_contexts_live;
};
#ifdef PS5WL_PS5
/* Only the compositor's 1 Hz diagnostics worker calls BUSY for up to four
 * quarantined HOST3D slices per tick. An EOF cannot revoke a guest mapping.
 * On successful HALT and GPUD drain, all guest slots are gone; release the
 * remaining quarantine before unregistering/unmapping the direct pool. */
int ps5wl_gpud_virgl_pool_reap(
    int (*busy)(uint64_t handle, uint64_t offset, size_t bytes, unsigned *slots),
    unsigned max_queries);
void ps5wl_gpud_virgl_pool_release_after_halt(void);
#endif
int ps5wl_gpud_memory_try_snapshot(struct ps5wl_gpud_memory_usage *out);
/* Call before backend initialization. NULL config or NULL/zero members select
 * defaults: PS5 host 1 GiB/context (512 MiB direct pool + 512 MiB flexible
 * SHM admission budget), device 3 GiB/context, max_ctx 64; native host host
 * 512 MiB/context, device 1 GiB/context, max_ctx 32. These are accounting
 * ceilings, not physical reservations or guarantees that backing is available.
 * Explicit nonzero byte limits override either default. VTEST_SOCKET_NAME
 * overrides the compiled vtest path, not an explicit path. Returns 0 or
 * negative errno; no process creation. */
int ps5wl_gpud_start(const struct ps5wl_gpud_config *config);
/* PS5 hardware-GL sessions call this before guest BOOT. Initialize the real
 * Zink/vrend renderer and require both virgl capsets; never boot a stock guest
 * when it would silently fall back to software GL. Returns 0 or -ENODEV. */
int ps5wl_gpud_require_virgl(void);
/* PS5: call on the compositor main thread after successful virgl preflight,
 * before guest donation/BOOT. Reserves one low-physical direct-memory pool;
 * 0 on success, negative errno on failure. Gpud owns its full lifetime. */
int ps5wl_gpud_prepare_virgl_staging_pool(void);
/* Stops accepting and disconnects clients. Returns -EBUSY if drain_ms expires
 * or the whole pool cannot be unmapped; retain a still-mapped pool and its
 * physical allocation. A failed physical release returns -EIO with its
 * descriptor retained for a later shutdown retry. */
int ps5wl_gpud_stop(unsigned drain_ms);
/* S2 (linux-dmabuf over shared memory): returns once the GPU work that every connection holding the shared-memory object `fd` (its creator and the importers,
 * resolved by object identity) had submitted BEFORE this call has retired, so the pages are final for what was drawn so far.  0 = idle, or `fd` is not a resource of
 * this server (nothing to wait for); -ETIMEDOUT after timeout_ms; -EBADF.  Never waits for work submitted afterwards.  Call from the compositor thread before it reads
 * the buffer the guest committed. */
int ps5wl_gpud_wait_resource_idle(int fd, unsigned timeout_ms);
#ifdef __cplusplus
}
#endif
#endif
