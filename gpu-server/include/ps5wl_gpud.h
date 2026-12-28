#ifndef PS5WL_GPUD_H
#define PS5WL_GPUD_H
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PS5WL_GPUD_VTEST_PATH "/system_tmp/ps5wl-gpu-0"
#define PS5WL_GPUD_RENDER_PATH "/system_tmp/ps5wl-gpu-lkl"
struct ps5wl_gpud_config {
    const char *vtest_path, *render_path;
    unsigned max_ctx;
};
/* Best-effort, nonblocking compositor summary of this process's GPU memory (virgl side). A busy GPUD lock returns -EBUSY without
 * writing *out. blob_shm_live is the SHM-route HOST3D (persistent buffer) memory, one copy: the guest's pages are the GL buffer's
 * storage. PS5 backing_live describes borrowed guest RAM, not extra compositor memory. */
struct ps5wl_gpud_memory_usage {
    uint64_t anon_live, blob_shm_live;
    uint64_t backing_live;
    uint64_t virgl_contexts_created, virgl_contexts_destroyed, virgl_contexts_live;
};
/* Threads on pooled stacks (gpud_threads.c). A PS5 default thread stack is 2 MiB of the process's flexible memory, and libthr keeps
 * a freed stack cached at the high-water mark: Steam's 15 parallel fossilize_replay contexts left 181 stacks (362 MiB) of flexible
 * memory that the game's 4K images then could not get. Pooled stacks are direct memory and are reused once their thread is joined.
 * Join with ps5wl_thread_join; a thread that would be detached goes to ps5wl_thread_adopt, whose reaper joins it after it returns. */
int ps5wl_thread_create(pthread_t *thread, void *(*entry)(void *), void *arg);
int ps5wl_thread_join(pthread_t thread, void **result);
int ps5wl_thread_adopt(pthread_t thread);
/* Makes every pooled stack slot now (160 x 512 KiB of direct memory); call right after the RAM donation.  0 or -ENOMEM. */
int ps5wl_gpud_reserve_stacks(void);
/* The process heap in the arena (common/bigheap, compositor/src/backend/ps5/alloc_site.c): the arena's addresses (`bytes`: all of them, or EINVAL), whole 2 MiB
 * units of guest pages anywhere in it, and units back.  0 or a positive errno; NULL at once when no pool chunk has room (the guest is asked for more).
 * own: for the process's own blocks, which may stay for the whole session: they share as few chunks as they fit in, and what a guest program causes
 * keeps out of those while others have room, so its chunks go back when it ends.  place and give_back allocate nothing, log nothing and touch no
 * thread-local storage: they run inside malloc and free, as wait and urgent do.
 * wait: until there is room for `bytes` (true), or until the guest brought nothing for 10 s, counted from the first call of a request at the earliest
 * (*until 0); 0.5 s for more than 16 MiB on the thread that holds the renderer's lock, which gets no reserve for it.
 * urgent: wait found no room for this thread's request, and it is the one that takes in the guest's chunks or one that thread may have to wait for (the
 * holder of the renderer's lock): memory kept back for the system may serve it.  wait lets such a thread try again for 10 ms first; the one that takes in
 * the chunks never waits for them. */
int ps5wl_gpud_heap_range(uint64_t bytes, void **base);
void *ps5wl_gpud_heap_place(size_t bytes, bool own);
void ps5wl_gpud_heap_give_back(void *at, size_t bytes, bool own);
bool ps5wl_gpud_heap_wait(size_t bytes, uint64_t *until);
bool ps5wl_gpud_heap_urgent(void);
#ifdef PS5WL_PS5
/* Reap native backing held past disconnect and log Venus bytes by backing. */
void ps5wl_gpud_log_venus_backing(void);
/* Logs how many threads Mesa/Zink/RADV/vrend started (live/created/peak) by entry function (gpud_threads.c). */
void ps5wl_gpud_log_threads(void);
/* Kernel view of this process's threads by name and wait channel (vtest/gpud_stall_kproc.h). */
void ps5wl_gpud_log_kernel_threads(void);
/* The compositor watchdog, once the main loop has been stuck for seconds: the registers (pc, _umtx_op object and operation) its signal handler recorded
 * from the main thread.  Logs the owner of the mutex it waits on and samples that one thread (vtest/gpud_stall_sample.h).  Present in builds with the stall sampler. */
void ps5wl_gpud_stall_main_waiter(uintptr_t rip, uintptr_t rdi, uintptr_t rsi);
/* The Venus PC sampler (core/venus_pc_profile.h), when a ring thread has sat in one _umtx_op wait for a second: the same report for the object it waits on
 * (`who` names the ring).  Present in builds with the stall sampler; the sampler holds a weak reference. */
void ps5wl_gpud_stall_ring_waiter(const char *who, uintptr_t rip, uintptr_t rdi, uintptr_t rsi);
/* The compositor's fatal-signal handler, before it exits: one raw line per registered gpud thread (pool threads, request workers) with the registers of a thread
 * blocked in _umtx_op (wait object rdi, operation rsi, value rdx) and the word at the wait object.  Async-signal-safe, once per process (vtest/gpud_stall_sample.h). */
void ps5wl_gpud_fatal_waits(void (*emit)(const char *text, size_t length), int (*module_of)(uintptr_t pc, const char **module, uintptr_t *offset));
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
 * attach returns addresses of every run and an opaque lifetime token on
 * success. On a failed rollback only the token is valid: detach is required.
 * detach returns negative errno and retains the token on failed UNMAP.
 * Calls for distinct resources may overlap. The provider owns serialization
 * of its pmap and mapping budget; gpud owns a single operation per token.
 * live counts every still-mapped call.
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
    unsigned (*live)(void *opaque);
    void (*forget)(void *opaque, void *token);
    void (*released)(void *opaque);
};
int ps5wl_gpud_rammap_enable(const struct ps5wl_gpud_rammap_ops *ops,
                             void *opaque, uint64_t guest_ram_bytes);
/* Guest pages for the GPU (gpu-server/core/gpud_guest.h): the compositor's backend over the donated direct memory.  Offsets are bytes
 * into guest RAM (the concatenation of the donated extents in donation order), lengths and VAs multiples of 16 KiB.
 * reserve: a VA range of `bytes` with no pages, aligned to `alignment` (a power of two, at least 16 KiB).  map: guest RAM [offset, offset + bytes) at va (inside a reservation), CPU and GPU
 * read/write, FIXED; -ENOMEM while the system's page-table pool is too low for it.  unmap: the pages at [va, va + bytes) go; keep = the
 * range stays the caller's without ever being free in between, and CPU and GPU accesses to it reach a spare block of no meaning (a hole would stop the
 * GPU), else the reservation goes too.  All return 0 or -errno and never wait for
 * memory.  Used for every guest-page mapping: dumb (2D) scanouts, guest-page textures and
 * buffers, Venus guest memory and the arena's pool chunks.  Bound after RAM donation, before guest BOOT; no staging, no copy. */
struct ps5wl_gpud_guest_ops {
    int (*reserve)(void *opaque, uint64_t bytes, uint64_t alignment, void **va);
    int (*map)(void *opaque, void *va, uint64_t offset, uint64_t bytes);
    int (*unmap)(void *opaque, void *va, uint64_t bytes, bool keep);
    /* 1 = the system's page tables have room for a mapping of `bytes` (RADV's own alias mappings ask before mapping), 0 = refuse */
    int (*room)(void *opaque, uint64_t bytes);
};
int ps5wl_gpud_guest_enable(const struct ps5wl_gpud_guest_ops *ops, void *opaque);
/* Base of the ticket's mapped window (and its bytes): a dumb scanout, a Venus blob, or a 3D image on scattered guest storage.  NULL for a
 * 3D image exported by its physical extent. */
struct ps5wl_gpud_scanout_ticket;
const void *ps5wl_gpud_scanout_window(const struct ps5wl_gpud_scanout_ticket *ticket, size_t *bytes);
#endif
int ps5wl_gpud_memory_try_snapshot(struct ps5wl_gpud_memory_usage *out);
/* Call before backend initialization. NULL config or NULL/zero members select defaults (max_ctx 64 on the PS5, 32 elsewhere).
 * VTEST_SOCKET_NAME overrides the compiled vtest path, not an explicit path. Starts the stock virglrenderer render server on a
 * thread of this process (Venus) and the vtest listener. Returns 0 or negative errno; no process creation. */
/* The guest's CLOCK_MONOTONIC in ns (0: unknown).  Guest GL timestamp query results are reported on it, as the guest reads
 * glGetInteger64v(GL_TIMESTAMP) from that clock.  Call before ps5wl_gpud_start. */
void ps5wl_gpud_set_guest_clock(uint64_t (*now_ns)(void));
int ps5wl_gpud_start(const struct ps5wl_gpud_config *config);
/* Stops accepting and disconnects clients. Returns 0 only after vtest,
 * scanout, virgl, render and Venus workers/fences have completed; -EBUSY
 * retains their owners and mappings for a later retry. A shared drain-budget
 * timeout alone must not latch a permanent GPU wedge or release donor RAM. */
int ps5wl_gpud_stop(unsigned drain_ms);
/* S2 (linux-dmabuf over shared memory): returns once the GPU work that every connection holding the shared-memory object `fd` (its creator and the importers,
 * resolved by object identity) had submitted BEFORE this call has retired, so the pages are final for what was drawn so far.  0 = idle, or `fd` is not a resource of
 * this server (nothing to wait for); -ETIMEDOUT after timeout_ms; -EBADF. Never waits for work submitted afterwards.
 * Diagnostic callers only: the Wayland thread uses the event-driven API below. */
int ps5wl_gpud_wait_resource_idle(int fd, unsigned timeout_ms);
/* Check the Venus backing's currently submitted, fenced producer prefix.
 * Returns 0 if ready (also for an unrelated FD), negative errno on refusal,
 * or 1 with a watch and a caller-owned event FD. A byte of value 1 means
 * ready; EOF without that byte means the producer was lost. Cancel the
 * watch and close the FD exactly once after the event or on abandonment. */
struct ps5wl_gpud_idle_watch;
int ps5wl_gpud_resource_ready_v1(int fd, struct ps5wl_gpud_idle_watch **watch, int *event_fd);
void ps5wl_gpud_resource_ready_cancel_v1(struct ps5wl_gpud_idle_watch *watch);
/* The same check without blocking: 0 ready (also an unrelated FD), 1 a producer is still pending (use ps5wl_gpud_resource_ready_v1 for a watch),
 * -EAGAIN gpud's idle lock is held right now (ask again through the blocking call), other negative errno: refused. */
int ps5wl_gpud_resource_ready_try_v1(int fd);
#ifdef __cplusplus
}
#endif
#endif
