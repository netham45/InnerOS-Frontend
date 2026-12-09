#ifndef PS5WL_GPUD_CORE_H
#define PS5WL_GPUD_CORE_H
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* Callbacks run on the context's fence watcher without bridge locks.
 * Destroy detaches the generation and joins any callback already in flight. */
typedef void (*gpud_retire_fn)(void *, uint32_t ring, uint64_t fence);
typedef void (*gpud_context_lost_fn)(void *);
size_t gpud_core_capset(void *data);
uint32_t gpud_core_context_create(const char *name, gpud_retire_fn retire,
                                  gpud_context_lost_fn lost, void *opaque, bool direct);
void gpud_core_context_destroy(uint32_t ctx);
/* The owner and age of the stock render control socket's framing lock. */
bool gpud_core_lock_owner(pthread_t *thread, uint64_t *since_ms, const char **what);
bool gpud_core_submit(uint32_t ctx, void *data, uint32_t bytes);
bool gpud_core_fence(uint32_t ctx, uint32_t flags, uint32_t ring, uint64_t fence);
#ifdef PS5WL_PS5
/* Private alias markers never block the compositor past its monotonic deadline. */
bool gpud_core_alias_fence(uint32_t ctx, uint32_t ring, uint64_t fence, uint64_t deadline_ms);
bool gpud_core_cancel_alias_fence(uint32_t ctx, uint32_t ring, uint64_t fence, uint64_t deadline_ms);
#endif
struct gpud_blob {
    int fd;           /* owned SHM descriptor, or -1 for a private Direct BO */
    uint32_t map_info;
    uint64_t handle;  /* sealed Direct registration; zero on the FD path */
};
bool gpud_core_blob(uint32_t ctx, uint32_t res, uint64_t blob, uint64_t size,
                    uint32_t flags, struct gpud_blob *out);
/* A Venus blob scanout export borrows a duplicate of the exact backing
 * resource in this context generation. Caller owns fd; serial prevents a
 * recycled resource id from acquiring an older image's ticket. */
struct gpud_scanout_blob {
    int fd;
    uint64_t bytes, serial;
};
int gpud_core_scanout_blob(uint32_t ctx, uint32_t res, struct gpud_scanout_blob *out);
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
#endif
