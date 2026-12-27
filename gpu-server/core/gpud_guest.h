/* SPDX-License-Identifier: MIT */
#ifndef PS5WL_GPUD_GUEST_H
#define PS5WL_GPUD_GUEST_H
/* Guest Linux pages mapped for the GPU.  The guest owns every page; gpud only maps the runs it is given:
 * on the PS5 through the compositor's backend (reserve VA + sceKernelMapDirectMemory FIXED, compositor/src/session_ps5_dumb.c), on the
 * FreeBSD test bed through mmap of /dev/mem at the physical addresses the core sends.  Nothing here allocates memory for the guest or
 * waits for any. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "ps5wl_gpu_guest.h"

#define GPUD_GUEST_PAGE (UINT64_C(16) << 10)        /* the PS5 mapping unit */
/* Every run address and length is a multiple of this: on the PS5 its mapping unit; on the test bed the host's page, as the runs are the
 * physical frames behind guest RAM (/dev/mem), and those are 4 KiB pieces wherever the host did not back it with larger pages. */
#ifdef PS5WL_PS5
#define GPUD_GUEST_RUN_UNIT GPUD_GUEST_PAGE
#else
#define GPUD_GUEST_RUN_UNIT (UINT64_C(4) << 10)
#endif
#define GPUD_GUEST_CHUNK (UINT64_C(2) << 20)        /* LKL_GPU_POOL_CHUNK */
#define GPUD_GUEST_CHUNK_ANY UINT32_MAX
#define GPUD_GUEST_RUNS_CHUNK 128u                  /* VT_RUNS_CHUNK: runs per wire message */
#define GPUD_GUEST_MAX_RUNS 24576u                  /* pieces the guest may have live in total */

/* The PS5 compositor installed its mapping backend / the test bed's /dev/mem opened. */
bool gpud_guest_backend_ready(void);

struct gpud_guest_run {
    uint64_t addr, length;   /* PS5: offset into guest RAM; FreeBSD test bed: physical address */
};

/* Runs arriving in VT_RUNS_CHUNK pieces ([total, start, n, 3 words per run]).  gpud_guest_runs_add returns 0 when the set is complete,
 * EINPROGRESS when more pieces are expected, an errno (the set is discarded) otherwise. */
struct gpud_guest_runs {
    struct gpud_guest_run *runs;
    uint32_t total, have;
};
int gpud_guest_runs_add(struct gpud_guest_runs *rx, const uint32_t *words, uint32_t n);
void gpud_guest_runs_reset(struct gpud_guest_runs *rx);

/* Runs placed back to back in one VA range (64 KiB aligned; from 2 MiB up congruent to the first run's guest offset modulo 2 MiB, rounded down to
 * 64 KiB), CPU and GPU read/write.  The range lives while it
 * has holds; the last drop unmaps it.  Each GPU import of the range (ps5wl_host_pointer_imported) holds it until the GPU's queue passed
 * its free (ps5wl_host_pointer_retired).  Observers keep the record (not the mapping) to read the outcome of that unmap: a proof of
 * retirement.  claim: the runs are handed over to the GPU (storage, a Venus blob): a page already handed over and still mapped is refused
 * (EINVAL); a window onto pages the guest keeps (a dumb scanout) does not claim them. */
struct gpud_guest_map;
enum gpud_guest_map_state { GPUD_GUEST_MAPPED, GPUD_GUEST_UNMAPPED, GPUD_GUEST_UNMAP_FAILED };
int gpud_guest_map_create(const struct gpud_guest_run *runs, uint32_t nruns, bool claim, struct gpud_guest_map **out);
/* Room promised ahead, so that a mapping whose answer nobody waits for finds it: address space and page tables for `want` bytes of maps no larger
 * than GPUD_GUEST_PROMISE_MAX, whatever their number and order.  `held`: what this holder has now.  Returns what it holds afterwards: `want`, or
 * `held` when there is no room for more; giving some back always works.  Nobody else is given promised room. */
#define GPUD_GUEST_PROMISE_MAX (UINT64_C(256) << 20)
uint64_t gpud_guest_promise(uint64_t held, uint64_t want);
/* gpud_guest_map_create (claimed runs) out of a promise of `held` bytes; the caller then gives back what the map took. */
int gpud_guest_map_create_promised(const struct gpud_guest_run *runs, uint32_t nruns, uint64_t held, struct gpud_guest_map **out);
#ifndef PS5WL_PS5
extern uint64_t gpud_guest_test_room;   /* tests: the bytes of addresses the page tables have room for */
#endif
/* Other pages behind parts of claimed maps, while the programs they belong to run: the guest needs the old ones for a screen image, which has to be one piece.  The first half
 * of the runs' bytes are mapped now, the second half are the new pages.  All of it moves or nothing: 0; EAGAIN: the GPU did not come to rest in time, or a page of the first
 * half is in no map (yet, or any more); EINVAL, ENOMEM; EIO: the maps may have either half, neither may be used again. */
int gpud_guest_move(const struct gpud_guest_run *runs, uint32_t nruns);
/* The driver's ps5wl_radv_memory_move, NULL: there is none, and nothing but this process's threads uses the maps. */
void gpud_guest_set_memory_move(ps5wl_memory_move_fn *fn);
void *gpud_guest_map_va(const struct gpud_guest_map *map);
uint64_t gpud_guest_map_bytes(const struct gpud_guest_map *map);
/* Another holder's view of `parent` (an import into another context): same pages and VA; its last drop releases one hold of the parent
 * instead of unmapping, so its state proves that this holder no longer uses the pages.  Created with one hold. */
int gpud_guest_map_child(struct gpud_guest_map *parent, struct gpud_guest_map **out);
void gpud_guest_map_hold(struct gpud_guest_map *map);
bool gpud_guest_map_try_hold(struct gpud_guest_map *map);   /* false: its last hold is already gone */
int gpud_guest_map_drop(struct gpud_guest_map *map);   /* EIO: this was the last hold and the pages could not be unmapped (never reuse them) */
void gpud_guest_map_observe(struct gpud_guest_map *map);
enum gpud_guest_map_state gpud_guest_map_state(const struct gpud_guest_map *map);
void gpud_guest_map_unobserve(struct gpud_guest_map *map);

/* Pool chunks (POOL_GIVE / POOL_TAKE).  The guest names each by an id that is free; take answers EBUSY while an arena allocation lies in the chunk.
 * GPUD_GUEST_CHUNK_ANY: an empty one, whose id comes back in *id, or EBUSY when the arena has no more than `spare` empty ones.  That number is what the
 * guest can afford: the arena wants no more until it is told another. */
int gpud_guest_pool_give(uint32_t id, const struct gpud_guest_run *runs, uint32_t nruns);
int gpud_guest_pool_take(uint32_t *id, uint32_t spare);
/* Chunks the arena wants: those with allocations plus up to 192 MiB of empty ones, at least 256 MiB unless the guest can spare less, plus what a request
 * that found no free run needs, until an allocation succeeds.  wait_wanted returns the current value as soon as it differs from `seen`, or after timeout_ms;
 * *settled = the arena holds exactly that many (the POOL_SUBSCRIBE connection's own thread waits here, never an allocation). */
uint32_t gpud_guest_pool_wanted(void);
uint32_t gpud_guest_pool_wait_wanted(uint32_t seen, unsigned timeout_ms, bool *settled);
/* Arena allocations on this thread may wait, bounded, for the chunks they asked for: only a client's own thread (a Venus context's ring
 * or command thread), never one other clients wait on. */
void gpud_guest_arena_wait_scope(bool enter);

/* The guest is stopped, no context and no renderer is left (GUEST_PAGES_RELEASE): the chunks in which only blocks of this process's heap still lie may be taken
 * back now.  The heap keeps their pages, mapped as they are, until the process ends: the direct memory is the process's own and is not released before. */
void gpud_guest_heap_keep(void);

/* Guest-RAM bytes gpud has mapped for any reason (GUEST_PAGES_RELEASE); counted before the first page of a mapping is placed. */
uint64_t gpud_guest_mapped_bytes(void);
/* A mapping is being placed right now. */
bool gpud_guest_changing(void);
/* What the pages of a guest program's shared image hold when that is not the rows the guest was told (vkr_linear.h, vkr_linear_tiled): one
 * image of the display's tiled layout, 4 bytes a pixel, over the whole mapping.  Set once, on the mapping a child views too, before the guest
 * can share the pages; false: linear rows. */
struct gpud_guest_image {
    uint32_t width, height;
    uint64_t physical, extent;   /* the one extent of direct memory behind it; extent 0: in several pieces */
};
void gpud_guest_map_set_image(struct gpud_guest_map *map, const struct gpud_guest_image *image);
bool gpud_guest_map_image(const struct gpud_guest_map *map, struct gpud_guest_image *image);
/* The map is OpenGL texture or buffer storage: its bytes count in gpud_guest_gl_bytes until it is unmapped (the video memory OpenGL is
 * told is in use). */
void gpud_guest_map_set_gl(struct gpud_guest_map *map);
uint64_t gpud_guest_gl_bytes(void);

/* SET_LIMITS: the Vulkan heap the game sees and the video memory OpenGL reports.  false until the core set them (a heap of 0 is a limit:
 * the guest promises Venus nothing). */
void gpud_guest_set_limits(uint64_t game_heap, uint64_t gl_vram);
bool gpud_guest_limits(uint64_t *game_heap, uint64_t *gl_vram);

/* Thread-local hand-over to Zink (ps5wl_storage_take / ps5wl_storage_probe): set before a vrend resource is created on this thread and
 * read back after it.  storage_end returns whether Zink took the storage; probe_end the dedicated size and alignment Zink asked for. */
void gpud_guest_storage_begin(void *va, uint64_t bytes);
bool gpud_guest_storage_end(void);
void gpud_guest_probe_begin(void);
bool gpud_guest_probe_end(uint64_t *bytes, uint64_t *alignment);
#ifdef PS5WL_PS5
/* Textures made on this thread inside this scope are screen buffers: in the display's layout, exportable to the compositor (Mesa 0014 asks
 * ps5wl_scanout_wanted). */
void gpud_guest_scanout_scope(bool enter);
#endif
/* Devices created on a thread inside this scope allocate from the arena (ps5wl_arena_device). */
void gpud_guest_device_scope(bool enter);
/* The host memory of a Venus device (its VkAllocationCallbacks): blocks of 64 KiB or more from the arena, smaller ones from the devices' own slab over
 * guest pages (common/bigheap, ps5wl_device_malloc), or the heap when that has no room; NULL when the arena cannot give a large block (never a heap
 * fallback for one).  free and realloc take only pointers these returned. */
void *gpud_guest_host_alloc(size_t size, size_t align);
void *gpud_guest_host_realloc(void *ptr, size_t size, size_t align);
void gpud_guest_host_free(void *ptr);

#ifndef PS5WL_PS5
/* FreeBSD test bed: guest physical addresses are mapped from this file (default /dev/mem). */
#define GPUD_GUEST_MEM_ENV "GPUD_GUEST_MEM"
#endif

#endif
