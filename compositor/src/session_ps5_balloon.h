/* PS5 session side of the GPU balloon (design: ~/lkl-kernel/docs/PS5_GPU_BALLOON.md, arena: gpu-server/dmem).
 *
 * The compositor and the gpud share one process; this adapter is compiled against the SEALED core receipt (LKL_CTL_BALLOON) and gives the arena its backend:
 *   ps5wl_balloon_configure()  LKL_CTL_BALLOON CONFIG before BOOT (device on, contiguous windows, free-memory floor). -ENOSYS: the core has no balloon, boot goes on without.
 *   ps5wl_balloon_start()      after a successful BOOT: the arena over the donation's extents (guest-RAM order); its thread is the only caller of GET / PUT / QUERY.
 *   ps5wl_balloon_stop()       after HALT (the epoch has changed: the arena is dead, nothing is PUT) or before it on an orderly stop (idle windows are PUT).
 * Consumers (any thread, dlsym-visible for RADV): ps5wl_radv_dmem_alloc / _free over direct-memory OFFSETS, the Venus pool's chunk hooks.
 * Rule that holds whatever the arena says: a direct-memory offset inside a donation extent is NEVER given to sceKernelReleaseDirectMemory (it belongs to the guest's donation).
 */
#ifndef PS5WL_SESSION_PS5_BALLOON_H
#define PS5WL_SESSION_PS5_BALLOON_H

#include <stddef.h>
#include <stdint.h>

#include "ps5wl_dmem.h"

struct ps5wl_balloon_cfg {
	uint64_t floor_bytes;                 /* guest free-memory floor the core keeps (default 2 GiB) */
	int contig;                           /* only physically consecutive windows are lent (always on the PS5) */
	void (*log)(const char *fmt, ...);    /* optional */
	/* The old path, used while the balloon is absent or refuses: today's sceKernelAllocateDirectMemory / Release. 0 or -errno. */
	int (*sdk_alloc)(uint64_t bytes, uint64_t align, uint64_t *dmem);
	int (*sdk_free)(uint64_t dmem, uint64_t bytes);
	int (*ctl)(unsigned op, void *args);  /* ps5wl_core_ctl: 0 or -errno (the core's errno numbers) */
	struct ps5wl_dmem_config arena;       /* zero = ps5wl_dmem_config_default */
};

/* 0, -ENOSYS (no balloon in this core: nothing changed), -EBUSY/-EINVAL/-EPERM/... */
int ps5wl_balloon_configure(const struct ps5wl_balloon_cfg *cfg);
/* ext[]: the donation's extents in donation (= guest RAM) order. ram_bytes: BOOT's RAM. 0, or -errno (the arena runs in SDK-fallback mode only when the core answers ENXIO to its first QUERY). */
int ps5wl_balloon_start(const struct ps5wl_dmem_ext *ext, unsigned next, uint64_t ram_bytes);
void ps5wl_balloon_stop(void);
/* The arena is running against the core (not fallback, not dead). */
int ps5wl_balloon_active(void);
/* Direct-memory bytes the GPU may draw from the balloon in total: guest RAM minus the floor (0 when not active): the budget's headroom. */
uint64_t ps5wl_balloon_capacity(void);

/* One allocation of `bytes` (16 KiB multiple) aligned to `alignment` (power of two): a single physically consecutive run of direct memory the caller maps with sceKernelMapDirectMemory.
 * 0, or -ENODEV (no balloon: the caller uses the SDK), -ENOMEM (refused: the caller may fall back to the SDK), -EINVAL. */
int ps5wl_radv_dmem_alloc(uint64_t bytes, uint64_t alignment, uint64_t *dmem);
/* The same for any in-process consumer (the Venus pool's chunks): bounded wait `timeout_ms`. */
int ps5wl_balloon_alloc(uint64_t bytes, uint64_t alignment, unsigned timeout_ms, uint64_t *dmem);
int ps5wl_balloon_free(uint64_t dmem, uint64_t bytes);
/* 0: consumed (arena memory, or inside a donation extent: the caller must NOT release it to the SDK); -ENOENT: not balloon memory, the caller releases it to the SDK. The caller has unmapped it. */
int ps5wl_radv_dmem_free(uint64_t dmem, uint64_t bytes);

#endif
