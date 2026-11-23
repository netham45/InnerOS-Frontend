#ifndef PS5WL_GPUD_CORE_H
#define PS5WL_GPUD_CORE_H
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* Callbacks run on vkr queue threads, including during context destruction. */
typedef void (*gpud_retire_fn)(void *, uint32_t ring, uint64_t fence);
size_t gpud_core_capset(void *data);
/* Mapped Venus SHM resource views are counted per process mapping (including
 * imported aliases), separately from charged host allocations. */
struct gpud_core_memory_snapshot {
    uint64_t host_charged, owned_shm_mapped, imported_shm_mapped;
    uint64_t host_peak, owned_shm_peak, imported_shm_peak;
};
struct gpud_core_memory_snapshot gpud_core_memory_snapshot(void);
/* The compositor's periodic summary must not wait for a GPUD worker. */
bool gpud_core_memory_try_snapshot(struct gpud_core_memory_snapshot *snapshot);
uint32_t gpud_core_context_create(const char *name, gpud_retire_fn, void *opaque);
void gpud_core_context_destroy(uint32_t ctx);
/* The thread holding the Venus core lock (vkr submits, fences, blobs, imports run under it), since when (CLOCK_MONOTONIC ms) and in which call; false when free. */
bool gpud_core_lock_owner(pthread_t *thread, uint64_t *since_ms, const char **what);
bool gpud_core_submit(uint32_t ctx, void *data, uint32_t bytes);
bool gpud_core_fence(uint32_t ctx, uint32_t flags, uint32_t ring, uint64_t fence);
/* An owned SHM descriptor on legacy paths; PS5-only -2 denotes a direct-pool
 * slice returned through pool_handle and pool_offset, never an fd. -1 means
 * failure. Pass NULL outputs on the unchanged native render-server protocol
 * (it cannot carry direct-memory slices). */
#define GPUD_BLOB_DIRECT (-2)
int gpud_core_blob(uint32_t ctx, uint32_t res, uint64_t blob, uint64_t size,
                   uint32_t flags, uint32_t *map_info,
                   uint64_t *pool_handle, uint64_t *pool_offset);
/* false when the context has no such resource (an owned blob or an import). */
bool gpud_core_unref(uint32_t ctx, uint32_t res);

/* S1 (dma-buf over SHM, docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.11).
 * Resource ids are unique across ALL contexts of the server (one counter): a context that imports another context's blob registers it under the SAME id, which is the id
 * the exporter's Venus embeds in its command stream (VkImportMemoryResourceInfoMESA.resourceId). */
uint32_t gpud_core_new_resource_id(void);          /* 0 = exhausted */
/* Registers the shared-memory object `fd` (at least `size` bytes; the descriptor is CONSUMED, closed on every path) as resource `res` of `ctx`.  Returns 0 or an errno:
 * EINVAL (bad arguments or a mapping failure), EEXIST (the context has `res` already), ENOENT (unknown context), EBUSY (the server is stopping). */
int gpud_core_import(uint32_t ctx, uint32_t res, int fd, uint64_t size);

/* vtest additions of S1 (private numbers, outside the range virglrenderer's vtest_protocol.h uses):
 *   GET_PARAM(GPUD_VCMD_PARAM_RESOURCE_IMPORT) -> [valid=1, value=1]  (every other server answers valid=0)
 *   GPUD_VCMD_RESOURCE_IMPORT [res_id, size_lo, size_hi, 0] + ONE data byte in a SEPARATE message carrying ONE SCM_RIGHTS descriptor -> reply [errno] (0 = ok);
 *   a failure never disconnects. */
#define GPUD_VCMD_RESOURCE_IMPORT       0x100u
#define GPUD_VCMD_PARAM_RESOURCE_IMPORT 0x100u
/* PS5 core DMEMPOOL v1: GET_PARAM -> [valid=1, value=1], then each
 * RESOURCE_CREATE_BLOB reply includes a 24-byte kind/handle/offset record.
 * The value is not advertised until the bound controller has exported a
 * real direct-memory pool; other platforms keep the old one-fd reply. */
#define GPUD_VCMD_PARAM_DMEM_BLOB       0x10a3u
#endif
