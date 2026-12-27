/* SPDX-License-Identifier: MIT */
#ifndef PS5WL_GPU_GUEST_H
#define PS5WL_GPU_GUEST_H
/* gpud <-> Mesa (PS5 RADV winsys and Zink; the FreeBSD test bed's Zink too).  Exported by gpud; Mesa declares the same prototypes as
 * weak symbols.  Memory behind these calls is guest Linux pages the guest gave or attached; gpud never waits for memory. */
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* 0 or errno.  64 KiB granularity inside the guest's pool chunks (one contiguous VA range across present chunks); thread safe.  A request
 * no free run fits asks the guest for its size at once; it waits for it (at most 2 s) only on a client's own thread, never on a shared one.
 * The range is CPU and GPU read/write, not cleared. */
int ps5wl_arena_alloc(uint64_t size, uint64_t align, void **va);
void ps5wl_arena_free(void *va, uint64_t size);
/* Asked by the winsys at device creation, on the creating thread: 1 = every allocation of that device comes from the arena (gpud's
 * devices), 0 = host direct memory (the compositor). */
int ps5wl_arena_device(void);
/* Thread local: 1 = (*va, *bytes) is the guest storage the next image/buffer memory must be bound to; the call consumes it. */
int ps5wl_storage_take(void **va, uint64_t *bytes);
/* Thread local: 1 = a size probe is running: the resource being created needs a dedicated allocation of required_bytes at alignment;
 * create nothing.  The call consumes the probe. */
int ps5wl_storage_probe(uint64_t required_bytes, uint64_t alignment);
/* RADV: a host-pointer BO over [pointer, pointer + bytes) was created (inside vkAllocateMemory, once it succeeded), and, exactly once per
 * such BO, it was retired: the GPU queue passed the work submitted before its memory was freed (never after a lost queue).  gpud keeps the
 * pages mapped in between; pointers that are not guest mappings are ignored.  Any thread, no RADV lock held. */
void ps5wl_host_pointer_imported(const void *pointer, uint64_t bytes);
/* 1 = map: the system's page tables keep their floor after a mapping of `bytes`; 0 = refuse it (out of device memory).  RADV asks before
 * each mapping it makes at an address of its own (32-bit window and capture/replay aliases of arena buffers). */
int ps5wl_gpu_map_room(uint64_t bytes);
void ps5wl_host_pointer_retired(const void *pointer, uint64_t bytes);
/* RADV's, looked up by gpud (NULL: a driver without a GPU of its own).  Other pages come behind mapped addresses: once the GPU has run what it was given, `move(data, 0)`
 * is called while it is given nothing more, then every address RADV made for the same pages (32-bit window, sparse bindings) is mapped again from the moved ones.  When
 * that fails, `move(data, 1)` puts the old pages back.  0; EAGAIN: the GPU was still at work after timeout_ns, nothing was called; what `move` returned; ENOMEM: all is as
 * before; EIO: it is not, some address may have either.  No RADV lock held, not from inside a bind. */
struct ps5wl_moved { const void *va; uint64_t bytes; };
typedef int ps5wl_memory_move_fn(const struct ps5wl_moved *moved, uint32_t count, uint64_t timeout_ns, int (*move)(void *data, int back), void *data);
/* Around every write of the CPU to a guest program's device memory (vkr's host image copies): no pages are moved meanwhile.  It may not wait for the GPU inside. */
void ps5wl_guest_write_begin(void);
void ps5wl_guest_write_end(void);
/* RADV, for a buffer of a device outside the arena that direct memory has no room for (Mesa 0219): a block of the process heap's guest pages, 64 KiB
 * aligned, or NULL; RADV maps it for the GPU at an address of its own.  In the compositor's executable (alloc_site.c). */
void *ps5wl_guest_block_alloc(uint64_t bytes);
void ps5wl_guest_block_free(void *block);
/* Mesa's state tracker, for every OpenGL context it creates: `trim` makes the calling thread's current context let go of textures another
 * context deleted and of batches the GPU has finished, without waiting.  gpud calls it while a freed texture's pages stay mapped. */
void ps5wl_gl_trim_register(void (*trim)(void));

#ifdef __cplusplus
}
#endif
#endif
