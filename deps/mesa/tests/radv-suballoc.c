/* SPDX-License-Identifier: MIT */
/* The winsys's small-buffer slabs (radv_ps5_suballoc.h): kernel allocations stay few as buffers grow, buffers never overlap and keep their contents, frees give
 * everything back.  cc -std=gnu11 -I<mesa>/src/amd/vulkan/winsys/ps5 radv-suballoc.c */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "radv_ps5_suballoc.h"

#define KIB UINT64_C(1024)
#define MIB (UINT64_C(1) << 20)
#define BUFFERS 4000

struct world {
   unsigned live_slabs, slabs_made, limit;
   bool balloon;                                                   /* the direct pool is short: slabs are 8 MiB of lent blocks */
};

static void *
slab_new(void *ctx, bool window32, bool contiguous, struct radv_ps5_slab_info *info)
{
   struct world *w = ctx;
   (void)window32;
   if (w->live_slabs == w->limit || (w->balloon && contiguous))
      return NULL;
   w->live_slabs++;
   w->slabs_made++;
   info->bytes = w->balloon ? 8 * MIB : RADV_PS5_SUB_SLAB_BYTES;
   info->contiguous = !w->balloon;
   return aligned_alloc(RADV_PS5_SUB_MAX_ALIGN, info->bytes);
}

static void
slab_drop(void *ctx, void *backing)
{
   struct world *w = ctx;
   w->live_slabs--;
   free(backing);
}

struct buffer {
   struct radv_ps5_slab *slab;
   uint64_t offset, bytes;
   uint8_t *at;
   uint8_t tag;
};

static uint32_t rng = 1;

static uint32_t
rnd(uint32_t n)
{
   rng = rng * 1103515245u + 12345u;
   return (rng >> 8) % n;
}

static void
check(const struct buffer *b)
{
   /* Every page's first and last byte: an overlap with a later buffer would have rewritten them. */
   for (uint64_t at = 0; at < b->bytes; at += RADV_PS5_SUB_PAGE_BYTES)
      assert(b->at[at] == b->tag && b->at[at + RADV_PS5_SUB_PAGE_BYTES - 1] == b->tag);
}

int
main(void)
{
   struct world w = {.limit = ~0u};
   const struct radv_ps5_suballoc_ops ops = {.ctx = &w, .slab_new = slab_new, .slab_drop = slab_drop};
   struct radv_ps5_suballoc pool = {0};
   static struct buffer buf[BUFFERS];
   uint64_t live = 0;

   /* The game's mix (SotTR's histogram: mostly 256 KiB - 1 MiB, some larger). */
   static const uint64_t sizes[] = {16 * KIB, 64 * KIB, 341 * KIB, 512 * KIB, 700 * KIB, 1 * MIB, 1344 * KIB, 4 * MIB};
   static const uint64_t aligns[] = {16 * KIB, 64 * KIB, 16 * KIB, 64 * KIB, 16 * KIB, 64 * KIB, 16 * KIB, 2 * MIB};

   for (unsigned round = 0; round < 6; round++) {
      for (unsigned i = 0; i < BUFFERS; i++) {
         struct buffer *b = &buf[i];
         if (b->slab && (round & 1) && rnd(3) == 0) {
            check(b);
            radv_ps5_suballoc_give(&pool, &ops, b->slab, b->offset, b->bytes);
            live -= b->bytes;
            b->slab = NULL;
         }
         if (!b->slab) {
            const unsigned k = rnd(8);
            b->bytes = (sizes[k] + RADV_PS5_SUB_PAGE_BYTES - 1) / RADV_PS5_SUB_PAGE_BYTES * RADV_PS5_SUB_PAGE_BYTES;
            b->slab = radv_ps5_suballoc_take(&pool, &ops, b->bytes, aligns[k], false, rnd(2), &b->offset);
            assert(b->slab && b->offset % aligns[k] == 0 && b->offset + b->bytes <= RADV_PS5_SUB_SLAB_BYTES);
            b->at = (uint8_t *)b->slab->backing + b->offset;
            b->tag = (uint8_t)(i * 7 + round);
            memset(b->at, b->tag, b->bytes);
            live += b->bytes;
         }
      }
      for (unsigned i = 0; i < BUFFERS; i++)
         check(&buf[i]);
      /* Kernel allocations follow the bytes, not the buffer count: the slabs are at least 60 % full. */
      assert(w.live_slabs * RADV_PS5_SUB_SLAB_BYTES * 6 / 10 <= live);
   }
   printf("radv-suballoc: %u buffers, %llu MiB live, in %u kernel allocations (%u made)\n", BUFFERS, (unsigned long long)(live >> 20), w.live_slabs, w.slabs_made);
   assert(w.live_slabs * 20 < BUFFERS);

   for (unsigned i = 0; i < BUFFERS; i++)
      radv_ps5_suballoc_give(&pool, &ops, buf[i].slab, buf[i].offset, buf[i].bytes);
   assert(w.live_slabs == 1);                                       /* the one spare */

   /* Too large, too aligned, or no slab to be had: the caller allocates on its own. */
   uint64_t offset;
   assert(!radv_ps5_suballoc_take(&pool, &ops, RADV_PS5_SUB_MAX_BYTES + 1, RADV_PS5_SUB_PAGE_BYTES, false, false, &offset));
   assert(!radv_ps5_suballoc_take(&pool, &ops, MIB, 4 * MIB, false, false, &offset));
   w.limit = w.live_slabs;
   unsigned fitted = 0;
   while (radv_ps5_suballoc_take(&pool, &ops, 4 * MIB, RADV_PS5_SUB_PAGE_BYTES, false, false, &offset))
      fitted++;
   assert(fitted == RADV_PS5_SUB_SLAB_BYTES / (4 * MIB));

   /* Balloon-backed slabs: never used by a buffer that must be one physical range, and given back as soon as they are empty.  A window buffer never shares a slab with one
    * outside the window. */
   struct world bw = {.limit = ~0u, .balloon = true};
   const struct radv_ps5_suballoc_ops bops = {.ctx = &bw, .slab_new = slab_new, .slab_drop = slab_drop};
   struct radv_ps5_suballoc bpool = {0};
   uint64_t o1, o2;
   struct radv_ps5_slab *a = radv_ps5_suballoc_take(&bpool, &bops, MIB, RADV_PS5_SUB_PAGE_BYTES, false, false, &o1);
   assert(a && a->pages == 8 * MIB / RADV_PS5_SUB_PAGE_BYTES && !a->contiguous);
   assert(!radv_ps5_suballoc_take(&bpool, &bops, MIB, RADV_PS5_SUB_PAGE_BYTES, false, true, &o2));
   struct radv_ps5_slab *win = radv_ps5_suballoc_take(&bpool, &bops, MIB, RADV_PS5_SUB_PAGE_BYTES, true, false, &o2);
   assert(win && win != a && bw.live_slabs == 2);
   radv_ps5_suballoc_give(&bpool, &bops, win, o2, MIB);
   radv_ps5_suballoc_give(&bpool, &bops, a, o1, MIB);
   assert(bw.live_slabs == 0 && !bpool.slabs);
   puts("radv-suballoc: ok");
   return 0;
}
