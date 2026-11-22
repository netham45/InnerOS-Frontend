#ifndef PS5WL_GPUD_H
#define PS5WL_GPUD_H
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
 * aliases overlap their owners and must not be added to physical usage. */
struct ps5wl_gpud_memory_usage {
    uint64_t anon_live, mirror_shm_live, venus_host_charged;
    uint64_t venus_owned_shm_mapped, venus_imported_shm_mapped;
    uint64_t pool_live, pool_bytes, backing_live;
    uint64_t virgl_contexts_created, virgl_contexts_destroyed, virgl_contexts_live;
};
int ps5wl_gpud_memory_try_snapshot(struct ps5wl_gpud_memory_usage *out);
/* Call before backend initialization. NULL config or NULL/zero members select
 * defaults: PS5 host quota128MiB/max_ctx2; host quota512MiB/max_ctx32;
 * device quota1GiB/context. VTEST_SOCKET_NAME overrides the compiled vtest
 * path, not an explicit path. Returns0 or negative errno; no process creation. */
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
