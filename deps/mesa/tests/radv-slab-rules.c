/* SPDX-License-Identifier: MIT */
/*
 * Which buffers of slab-eligible size share a slab, through the winsys's real buffer functions (radv_ps5_bo.c over the host model's platform): the exportable, shared,
 * scanout, replayable and imported ones never do, and a sparse bind of a slabbed buffer reaches that buffer's own pages.
 * Link it with the objects of a host build of the patched Mesa configured with -Dradv-winsys=ps5 (the same link line as libvulkan_radeon.so, with this as an executable).
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "radv_ps5_winsys.h"

#define KIB UINT64_C(1024)

static struct radv_ps5_winsys ws;

static struct radv_ps5_bo *
create(uint64_t bytes, unsigned flags)
{
   struct radeon_winsys_bo *bo = NULL;
   const VkResult result = ws.base.buffer_create(&ws.base, bytes, 0x4000, RADEON_DOMAIN_VRAM, (enum radeon_bo_flag)flags, 0, 0, &bo);
   assert(result == VK_SUCCESS && bo);
   return radv_ps5_bo(bo);
}

int
main(void)
{
   assert(radv_ps5_platform_init());
   /* Only the queue's locks and counters are touched by the buffer functions; nothing is submitted. */
   static uint32_t marker;
   ws.queue = calloc(1, sizeof(*ws.queue));
   ws.queue->marker = &marker;
   radv_ps5_bo_init_functions(&ws);

   const unsigned priv = RADEON_FLAG_NO_INTERPROCESS_SHARING;
   static const uint64_t sizes[] = {16 * KIB, 64 * KIB, 341 * KIB, 1024 * KIB, 4096 * KIB};
   for (unsigned i = 0; i < 5; i++) {
      const uint64_t n = sizes[i];
      uint64_t physical, size;

      /* Private buffers of these sizes are slabbed: GPU-only, CPU-visible, and window ones. */
      assert(create(n, priv | RADEON_FLAG_NO_CPU_ACCESS)->memory.slab);
      assert(create(n, priv | RADEON_FLAG_CPU_ACCESS)->memory.slab);
      assert(create(n, priv | RADEON_FLAG_CPU_ACCESS | RADEON_FLAG_32BIT)->memory.slab);

      /* Exportable device-local memory (no NO_INTERPROCESS_SHARING: the display's and the compositor's images, VkExportMemoryAllocateInfo). */
      struct radv_ps5_bo *bo = create(n, RADEON_FLAG_NO_CPU_ACCESS);
      assert(!bo->memory.slab);
      /* Exportable host-visible memory: a shared-memory object with its own fd. */
      bo = create(n, RADEON_FLAG_CPU_ACCESS);
      assert(!bo->memory.slab && bo->memory.shared);
      int fd = -1;
      assert(ws.base.buffer_get_fd(&ws.base, &bo->base, &fd) && fd >= 0);
      /* ... and its import is that object again, not a slab. */
      struct radeon_winsys_bo *imported = NULL;
      assert(ws.base.buffer_from_fd(&ws.base, fd, 0, &imported, &size) == VK_SUCCESS && !radv_ps5_bo(imported)->memory.slab);
      /* The renderer's direct export to the guest (CPU access + zeroed + private), a scanout image and a replayable address. */
      assert(!create(n, priv | RADEON_FLAG_CPU_ACCESS | RADEON_FLAG_ZERO_VRAM)->memory.slab);
      assert(!create(n, priv | RADEON_FLAG_NO_CPU_ACCESS | RADEON_FLAG_PS5_CONTIGUOUS)->memory.slab);
      assert(!create(n, priv | RADEON_FLAG_CPU_ACCESS | RADEON_FLAG_REPLAYABLE)->memory.slab);
      (void)physical;

      /* A sparse resource bound to the second half of a slabbed buffer (when it has one) reads and writes that buffer's pages and nothing of its neighbours'. */
      struct radv_ps5_bo *before = create(n, priv | RADEON_FLAG_CPU_ACCESS);
      struct radv_ps5_bo *mine = create(n, priv | RADEON_FLAG_CPU_ACCESS);
      struct radv_ps5_bo *after = create(n, priv | RADEON_FLAG_CPU_ACCESS);
      assert(mine->memory.slab && mine->memory.slab_offset);
      memset(before->memory.cpu, 0xb1, n);
      memset(mine->memory.cpu, 0x22, n);
      memset(after->memory.cpu, 0xa3, n);
      struct radv_ps5_bo *sparse = create(n, RADEON_FLAG_VIRTUAL);
      const uint64_t from = n / 2 / 0x4000 * 0x4000, len = (n - from) / 0x4000 * 0x4000;
      assert(ws.base.buffer_virtual_bind(&ws.base, &sparse->base, 0, len, &mine->base, from) == VK_SUCCESS);
      uint8_t *view = sparse->memory.cpu;
      for (uint64_t at = 0; at < len; at += 0x1000)
         assert(view[at] == 0x22);
      memset(view, 0x5c, len);
      for (uint64_t at = 0; at < n; at += 0x1000) {
         assert(mine->memory.cpu[at] == (at >= from && at < from + len ? 0x5c : 0x22));
         assert(before->memory.cpu[at] == 0xb1 && after->memory.cpu[at] == 0xa3);
      }
   }
   puts("radv-slab-rules: ok");
   return 0;
}
