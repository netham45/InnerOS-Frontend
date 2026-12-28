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
/* program: the guest process the context is for, or 0 (vkr_context_set_program). The context itself is made later, by its worker. */
uint32_t gpud_core_context_create(const char *name, uint64_t program, gpud_retire_fn retire,
                                  gpud_context_lost_fn lost, void *opaque);
void gpud_core_context_destroy(uint32_t ctx);
/* FN1: venus fence/blob ledger for the watchdog (gpud_core_fe_stats never blocks; busy = locks it skipped). oldest_fence_ns is 0 with no
 * queued fence. fences_live also counts a fence whose retire callback is running. */
enum { GPUD_FE_PINS = 64 };
struct gpud_core_fe_stats {
    uint32_t contexts, fences_live, oldest_ctx, res_live, blob_infl, busy;
    uint64_t oldest_fence_ns, fences_enq, lost_ctx;
};
void gpud_core_fe_stats(struct gpud_core_fe_stats *out);
/* The owner and age of the stock render control socket's framing lock. */
bool gpud_core_lock_owner(pthread_t *thread, uint64_t *since_ms, const char **what);
bool gpud_core_submit(uint32_t ctx, void *data, uint32_t bytes);
bool gpud_core_fence(uint32_t ctx, uint32_t flags, uint32_t ring, uint64_t fence);
struct gpud_blob {
    int fd;           /* owned SHM descriptor */
    uint32_t map_info;
};
bool gpud_core_blob(uint32_t ctx, uint32_t res, uint64_t blob, uint64_t size,
                    uint32_t flags, struct gpud_blob *out);
/* A Venus blob scanout export borrows a duplicate of the exact backing
 * resource in this context generation. Caller owns fd; serial prevents a
 * recycled resource id from acquiring an older image's ticket. */
struct gpud_scanout_blob {
    int fd;                       /* -1 for guest pages: then guest is held for the caller (gpud_guest_map_drop) */
    struct gpud_guest_map *guest;
    uint64_t bytes, serial;
};
int gpud_core_scanout_blob(uint32_t ctx, uint32_t res, struct gpud_scanout_blob *out);
/* false when the context has no such resource (an owned blob or an import). */
bool gpud_core_unref(uint32_t ctx, uint32_t res);

/* Guest pages (gpud_guest.h).  A Venus blob over the pages of `map` (RESOURCE_CREATE_BLOB_PAGES), or an import of another context's
 * guest-page blob under its id: the context's resource holds the mapping.  0 or an errno. */
struct gpud_guest_map;
int gpud_core_blob_pages(uint32_t ctx, uint32_t res, uint64_t size, struct gpud_guest_map *map, bool creator);
/* The mapping of the live guest-page blob `res` (any context), held for the caller; NULL if there is none. */
struct gpud_guest_map *gpud_core_guest_blob(uint32_t res);
/* RESOURCE_RETIRE GUEST_BLOB, on any connection: 0 = done (every page of the blob is unmapped, after every GPU queue that used it passed
 * its free; reported once, then the id is forgotten), 1 = pending (still mapped: no time limit), 2 = refused (unknown or already reported,
 * or the unmap failed: the pages must never be reused). */
enum { GPUD_GUEST_RETIRE_DONE, GPUD_GUEST_RETIRE_PENDING, GPUD_GUEST_RETIRE_REFUSED };
unsigned gpud_core_retire_blob(uint32_t res);
/* What became of a mapping its user let go of (the caller observes it): DONE only once every GPU import of the pages let go too and they
 * are unmapped.  gpud_guest_map_drop's 0 does not say that: a freed import holds the pages until the GPU passed the work before the free. */
unsigned gpud_core_pages_released(const struct gpud_guest_map *map);
/* Drops the caller's hold and waits, at most 2 s, until the pages are unmapped: 0, or EIO (they stay mapped: never reuse them). */
int gpud_core_release_pages(struct gpud_guest_map *map);
/* CONTEXT_CLOSING: the context's Vulkan devices go now; the connection stays for its UNREFs. */
void gpud_core_context_closing(uint32_t ctx);
/* No Venus context is open (GUEST_PAGES_RELEASE). */
bool gpud_core_idle(void);

/* S1 (dma-buf over SHM, docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.11).
 * Resource ids are unique across ALL contexts of the server (one counter): a context that imports another context's blob registers it under the SAME id, which is the id
 * the exporter's Venus embeds in its command stream (VkImportMemoryResourceInfoMESA.resourceId). */
uint32_t gpud_core_new_resource_id(void);          /* 0 = exhausted */
uint32_t gpud_core_new_resource_ids(uint32_t n);   /* the first of n in a row; 0 = exhausted */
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
