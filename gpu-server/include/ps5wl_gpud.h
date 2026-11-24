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
 * blob_shm_live is the SHM-route HOST3D (persistent buffer) memory, one copy: the guest's
 * pages are the GL buffer's storage. Direct-pool blob pages appear in blob_pool_live instead.
 * PS5 backing_live describes borrowed guest RAM, not extra compositor
 * memory; zero-staging leaves pool_* and anon_live at zero. */
struct ps5wl_gpud_memory_usage {
    uint64_t anon_live, blob_shm_live, blob_pool_live;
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
/* Logs how many threads Mesa/Zink/RADV/vrend started (live/created/peak) by entry function (gpud_threads.c). */
void ps5wl_gpud_log_threads(void);
/* Kernel view of this process's threads by name and wait channel (vtest/gpud_stall_kproc.h). */
void ps5wl_gpud_log_kernel_threads(void);
#endif
#if defined(PS5WL_PS5) || defined(PS5WL_GPUD_INPLACE_TEST)   /* the host in-place test drives the same registry (tests/host-inplace.c) */
/* An untrusted Wayland descriptor is NOT permission to map direct memory.
 * Compare all 23 words against the live export before calling the SDK.
 * Acquire does no GL/Vulkan work, takes only the short registry mutex (no
 * trylock: contention must not fail an image) and returns a positive errno on
 * refusal. The returned ticket
 * pins the image independently of the core's SCANOUT_RELEASE/anchor loss.
 * Release schedules destruction away from the Wayland main thread, after
 * the imported VkImage/scene addon and physical mapping are gone. */
struct ps5wl_gpud_scanout_ticket;
int ps5wl_gpud_scanout_acquire(uint64_t handle, const uint32_t *desc,
                              size_t words, struct ps5wl_gpud_scanout_ticket **ticket);
void ps5wl_gpud_scanout_release(struct ps5wl_gpud_scanout_ticket *ticket);
#endif
#if defined(PS5WL_PS5) || defined(PS5WL_GPUD_INPLACE_TEST)
/* PS5 virgl in-place guest backing. The compositor binds these callbacks
 * after RAM donation and the RAMMAP self-test, before guest BOOT; gpud is
 * built independently and must never include an unsealed core ABI header.
 * attach returns addresses of every run and an opaque lifetime token.
 * detach returns negative errno and RETAINS that token on failed UNMAP.
 * reap retries failed rollback windows; live counts every still-mapped call.
 * The existing sleeping gpud watchdog handles core HALT quiescence off the
 * Wayland main loop. No anonymous/direct staging is a PS5 fallback.
 * forget and released are OPTIONAL (NULL = the old ops set, retain on a QUERY
 * failure). When QUERY answers -ENXIO the core has released guest RAM and has
 * already revoked every window (a detach/UNMAP could only fail ENOENT): the
 * watchdog then drops each in-place window with forget (bookkeeping only, NO
 * ctl call; the callee releases the token) and calls released once (resets the
 * adapter's window budget) before done. */
struct ps5wl_gpud_rammap_run {
    uint64_t offset, length;
};
struct ps5wl_gpud_rammap_ops {
    int (*attach)(void *opaque, const struct ps5wl_gpud_rammap_run *runs,
                  unsigned nruns, void **addresses, void **token);
    int (*detach)(void *opaque, void *token);
    int (*query)(void *opaque, unsigned *state);
    int (*done)(void *opaque);
    int (*fail)(void *opaque);
    unsigned (*reap)(void *opaque);
    unsigned (*live)(void *opaque);
    void (*forget)(void *opaque, void *token);
    void (*released)(void *opaque);
};
int ps5wl_gpud_rammap_enable(const struct ps5wl_gpud_rammap_ops *ops,
                             void *opaque, uint64_t guest_ram_bytes);
/* Dumb (2D) scanouts, zero copy: the core exports the BO's guest-RAM runs
 * (SCANOUT_DUMB_BEGIN/RUNS, GET_PARAM 0x10A4 = 2). map places the runs (frame
 * offsets, 16 KiB groups, all but the last a whole number of groups) back to
 * back in ONE contiguous, GPU-importable range and returns its base and a
 * lifetime token; unmap returns -errno and RETAINS the token on failure (the
 * guest pages must never be returned while a view may exist). The
 * compositor binds this after RAM donation; no staging, no copy fallback. */
struct ps5wl_gpud_dumb_ops {
    int (*map)(void *opaque, const struct ps5wl_gpud_rammap_run *runs, unsigned nruns,
               void **base, void **token);
    int (*unmap)(void *opaque, void *token);
};
int ps5wl_gpud_dumb_enable(const struct ps5wl_gpud_dumb_ops *ops, void *opaque,
                           uint64_t guest_ram_bytes);
/* Base of a dumb scanout ticket's mapped window (and its bytes); NULL for 3D. */
struct ps5wl_gpud_scanout_ticket;
const void *ps5wl_gpud_scanout_window(const struct ps5wl_gpud_scanout_ticket *ticket, size_t *bytes);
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
/* Stops accepting and disconnects clients. Returns -EBUSY if worker/vrend
 * drain expires; native process retains renderer and guest windows until
 * the core HALT quiesce succeeds. */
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
