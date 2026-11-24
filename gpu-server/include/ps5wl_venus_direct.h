/* PS5 only: physical direct-memory Venus pool shared by the controller and gpud.
 * Native/FreeBSD builds do not include or link the pool implementation. */
#ifndef PS5WL_VENUS_DIRECT_H
#define PS5WL_VENUS_DIRECT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ps5wl_venus_allocation {
    void *address;           /* Host CPU mapping of the physical pages. */
    size_t span;             /* Whole 16 KiB pages, including end padding. */
    uint64_t offset;        /* 16 KiB-aligned byte offset from pool base. */
    uint64_t pool_handle;   /* Core-exported opaque handle, never a physical address. */
    uintptr_t allocation_id; /* Generation-checked internal slice identity. */
    uint64_t physical;       /* Exact direct-memory byte address; never a pool handle. */
};

/* Controller main thread, BEFORE guest RAM donation/BOOT: reserve up to
 * requested_bytes, rounded DOWN to 2 MiB leaves. The entire guest_donation_bytes
 * must still fit a contiguous 1 GiB-aligned upper physical run after reserve;
 * 512 MiB low contiguous RADV floor + 64 MiB VideoOut margin stay untouched.
 * Log is required. Returns 0 or negative errno. Neither arg is a fallback
 * size: the owner supplies its measured/exposed Vulkan memory budget here. */
int ps5wl_venus_prepare(size_t requested_bytes, size_t guest_donation_bytes,
                        void (*log)(const char *, ...));

/* Before calling register, the bound controller exports the pool's mapped VA
 * and capacity using core DMEM_EXPORT. Caller MUST pass that real, nonzero
 * core handle; the allocator cannot authenticate an opaque handle by itself.
 * Controller releases the export via DMEM_RELEASE AFTER all guest UNREF and
 * HALT, then unregisters the exact handle. A registered pool stays ready
 * while allocations exist. Concurrent calls are mutex-protected. */
int ps5wl_venus_mapping(void **address, size_t *length);
int ps5wl_venus_register(uint64_t pool_handle);
int ps5wl_venus_unregister(uint64_t pool_handle);
int ps5wl_venus_ready(void);
int ps5wl_venus_capacity(size_t *length, size_t *free_bytes);

/* Called by vkr only after register. Alignment must be a power of two;
 * allocation always has at least 16 KiB alignment and span granularity.
 * On failure out is untouched. ps5wl_venus_free ignores and logs stale ids
 * rather than freeing another live slice. No SDK calls on either hot path. */
int ps5wl_venus_alloc(size_t bytes, size_t alignment,
                      struct ps5wl_venus_allocation *out);
void ps5wl_venus_free(struct ps5wl_venus_allocation *allocation);

/* The direct-memory address of [address, address + length) when it lies in one pool chunk (0), else -ENOENT. RADV looks this up (dlsym)
 * for a host-pointer import so that a sparse resource can map the same pages at its own addresses. */
int ps5wl_venus_physical_of(const void *address, size_t length, uint64_t *physical);

/* 1 when [address, address + length) lies in a pool chunk the pool granted GPU read/write access to when it mapped it (one sceKernelMprotect per
 * chunk), else 0. RADV's host-pointer import looks this up (dlsym) and then skips its own per-allocation grant. */
int ps5wl_venus_gpu_granted(const void *address, size_t length);

/* Controller main thread ONLY after a successful guest HALT (or before BOOT
 * if startup failed), all UNREF and DMEM_RELEASE, and gpud/vkr worker drain.
 * Refuses a live slice or registered export even if guest_halted is true;
 * failed unmap/release retains ownership so teardown can be retried. */
int ps5wl_venus_release(bool guest_halted);

/* Growth: the controller supplies the core side of a chunk (LKL_CTL_DMEMPOOL EXPORT / RELEASE for a range this process has mapped;
 * RELEASE is refused with -EBUSY while a guest blob maps the chunk).
 * With ops set, a request that fits no chunk takes another chunk from the console's remaining direct memory (admitted by the
 * VENUS_POOL budget, so RADV keeps its reserve) and ps5wl_venus_trim() gives idle grown chunks back. Without ops the pool is the
 * single chunk reserved by prepare(). */
struct ps5wl_venus_ops {
    int (*export_range)(void *address, size_t length, uint64_t *handle);
    int (*release_range)(uint64_t handle);
    /* Optional (NULL = direct memory comes from the SDK only): the GPU balloon's arena.  dmem_alloc returns one physically contiguous run
     * of `length` bytes (2 MiB aligned) of guest RAM the guest lent, as a direct-memory offset (0 or -errno; the pool then maps it with
     * sceKernelMapDirectMemory exactly as an SDK-allocated range).  dmem_free gives such a run back after the pool unmapped it: 0 = consumed,
     * never released to the SDK (it lies in the guest donation), -ENOENT = not the arena's.  A failed dmem_alloc falls back to the SDK
     * path; chunk 0 (reserved before BOOT) is always SDK memory. */
    int (*dmem_alloc)(size_t length, size_t alignment, int64_t *physical);
    int (*dmem_free)(int64_t physical, size_t length);
};
void ps5wl_venus_set_ops(const struct ps5wl_venus_ops *ops);
int ps5wl_venus_trim(uint64_t now_ms, bool force);

#ifdef __cplusplus
}
#endif
#endif
