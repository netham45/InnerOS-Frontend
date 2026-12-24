/* SPDX-License-Identifier: MIT */
/* Host test of radv_ps5_direct_ranges.h: the free-extent walk, scattered pieces and their mapping (patch 0042), and the walk of memory by the direct
 * memory behind its address (patch 0140: a host-pointer import of guest RAM in a sparse bind; patch 0194: the GPU server's arena aliased into the
 * 32-bit window, a placed mapping, the one-extent query).
 *   cc -std=gnu11 -Wall -Wextra -Werror -I<mesa>/src/amd/vulkan/winsys/ps5 deps/mesa/tests/radv-direct-memory.c -o radv-direct-memory && ./radv-direct-memory */
#include <assert.h>
#include <stdio.h>

#include "radv_ps5_direct_ranges.h"

#define MIB (UINT64_C(1) << 20)
#define PAGE RADV_PS5_PAGE_BYTES

static uint64_t
min64(uint64_t a, uint64_t b)
{
   return a < b ? a : b;
}

static const struct radv_ps5_direct_piece holes[] = {
   {64 * MIB, 12 * MIB}, {96 * MIB, 16 * MIB}, {150 * MIB, 41 * MIB},
   {290 * MIB, 9 * MIB}, {322 * MIB, 13 * MIB},
};

static bool
find_hole(void *data, uint64_t start, uint64_t end, uint64_t alignment, struct radv_ps5_direct_piece *piece)
{
   (void)data;
   assert(alignment == PAGE);
   *piece = (struct radv_ps5_direct_piece){0};
   for (unsigned i = 0; i < sizeof(holes) / sizeof(holes[0]); ++i) {
      const uint64_t base = (uint64_t)holes[i].physical;
      const uint64_t a = base > start ? base : start;
      const uint64_t b = min64(base + holes[i].bytes, end);
      if (a < b && b - a > piece->bytes)
         *piece = (struct radv_ps5_direct_piece){a, b - a};
   }
   return piece->bytes != 0;
}

static bool
find_page(void *data, uint64_t start, uint64_t end, uint64_t alignment, struct radv_ps5_direct_piece *piece)
{
   (void)data;
   if (end - start < 2 * alignment)
      return false;
   *piece = (struct radv_ps5_direct_piece){start, alignment};
   return true;
}

struct maps {
   struct radv_ps5_direct_piece piece[8];
   uint64_t offset[8];
   unsigned count, fail_at;
   uint64_t bytes;
};

static bool
map(void *data, uint64_t offset, uint64_t bytes, int64_t physical)
{
   struct maps *m = data;
   assert(offset == m->bytes && m->count < 8);
   if (m->count == m->fail_at)
      return false;
   m->offset[m->count] = offset;
   m->piece[m->count++] = (struct radv_ps5_direct_piece){physical, bytes};
   m->bytes += bytes;
   return true;
}

struct fragmented {
   unsigned used, fail_at;
};

static const struct radv_ps5_direct_piece small_holes[] = {{MIB, 576 * 1024}, {2 * MIB, 128 * 1024}};

static bool
find_small_hole(void *data, uint64_t start, uint64_t end, uint64_t alignment, struct radv_ps5_direct_piece *piece)
{
   struct fragmented *f = data;
   assert(start == 0 && end == 4 * MIB && alignment == 64 * 1024);
   if (f->used == sizeof(small_holes) / sizeof(small_holes[0]))
      return false;
   *piece = small_holes[f->used];
   return true;
}

static int64_t
claim_small_hole(void *data, const struct radv_ps5_direct_piece *extent, uint64_t bytes, uint64_t alignment)
{
   struct fragmented *f = data;
   assert(extent->physical % alignment == 0 && bytes == extent->bytes);
   return f->used == f->fail_at ? -1 : small_holes[f->used++].physical;
}

/* A mapping of guest RAM as the GPU server makes it: runs of the guest's pages mapped back to back from VA_BASE, one map entry each (what
 * sceKernelVirtualQuery reports). Runs 1 and 2 continue each other physically, as two neighbouring 2 MiB blocks of the guest often do. */
#define VA_BASE UINT64_C(0x7000000000)
static const struct {
   uint64_t va_offset, bytes;
   int64_t physical;
} runs[] = {
   {0, 2 * MIB, 900 * (int64_t)MIB},
   {2 * MIB, 2 * MIB, 40 * (int64_t)MIB},
   {4 * MIB, 64 * 1024, 42 * (int64_t)MIB},
   {4 * MIB + 64 * 1024, 64 * 1024, 7 * (int64_t)MIB},
};
static unsigned queries;

static bool
guest_extent(void *data, uint64_t va, int64_t *physical, uint64_t *bytes)
{
   (void)data;
   queries++;
   for (unsigned i = 0; i < sizeof(runs) / sizeof(runs[0]); ++i) {
      const uint64_t start = VA_BASE + runs[i].va_offset;
      if (va >= start && va < start + runs[i].bytes) {
         *physical = runs[i].physical + (int64_t)(va - start);
         *bytes = start + runs[i].bytes - va;
         return true;
      }
   }
   return false; /* a hole: nothing mapped, or not direct memory */
}

int
main(void)
{
   bool complete;
   uint64_t total = radv_ps5_direct_free_total(1000 * MIB, find_hole, NULL, &complete);
   assert(complete && total == 91 * MIB); /* largest is 41 MiB */
   total = radv_ps5_direct_free_total(0, find_hole, NULL, &complete);
   assert(complete && !total);
   total = radv_ps5_direct_free_total(1000 * MIB, find_page, NULL, &complete);
   assert(!complete && total > 0 && total <= RADV_PS5_MAX_DIRECT_PIECES * PAGE); /* bounded: a lower bound */

   struct fragmented f = {.fail_at = 2};
   struct radv_ps5_direct_piece acquired[RADV_PS5_MAX_DIRECT_PIECES];
   const uint64_t request = 704 * 1024; /* Act 1→2: largest contiguous extent was 576 KiB. */
   unsigned count;
   assert(small_holes[0].bytes < request && request < RADV_PS5_LARGE_BYTES);
   assert(radv_ps5_direct_claim_pieces(request, 4 * MIB, 64 * 1024, find_small_hole, claim_small_hole, &f, acquired, &count));
   assert(count == 2 && acquired[0].bytes == 576 * 1024 && acquired[1].bytes == 128 * 1024);
   struct maps small_maps = {.fail_at = 3};
   assert(radv_ps5_direct_map_range(acquired, count, 0, request, map, &small_maps));
   assert(small_maps.count == 2 && small_maps.bytes == request);
   f = (struct fragmented){.fail_at = 1};
   assert(!radv_ps5_direct_claim_pieces(request, 4 * MIB, 64 * 1024, find_small_hole, claim_small_hole, &f, acquired, &count));
   assert(count == 1 && acquired[0].physical == small_holes[0].physical);

   const struct radv_ps5_direct_piece pieces[] = {{96 * MIB, 16 * MIB}, {150 * MIB, 41 * MIB}, {64 * MIB, 12 * MIB}};
   struct maps m = {.fail_at = 8};
   assert(radv_ps5_direct_map_range(pieces, 3, 12 * MIB, 48 * MIB, map, &m));
   assert(m.count == 3 && m.bytes == 48 * MIB);
   assert(m.piece[0].physical == 108 * MIB && m.piece[0].bytes == 4 * MIB);
   assert(m.piece[1].physical == 150 * MIB && m.piece[1].bytes == 41 * MIB);
   assert(m.piece[2].physical == 64 * MIB && m.piece[2].bytes == 3 * MIB);
   m = (struct maps){.fail_at = 1};
   assert(!radv_ps5_direct_map_range(pieces, 3, 12 * MIB, 48 * MIB, map, &m));
   assert(m.count == 1 && m.bytes == 4 * MIB);
   m = (struct maps){.fail_at = 8};
   assert(!radv_ps5_direct_map_range(pieces, 3, 80 * MIB, 20 * MIB, map, &m));
   assert(m.count == 0);

   /* Guest RAM behind an address: the whole range, the physically continuous runs 1 and 2 handed over as one piece (one map entry, not two). */
   const uint64_t guest_bytes = 4 * MIB + 128 * 1024;
   m = (struct maps){.fail_at = 8};
   assert(radv_ps5_direct_map_va(VA_BASE, 0, guest_bytes, guest_extent, NULL, map, &m));
   assert(m.count == 3 && m.bytes == guest_bytes);
   assert(m.offset[0] == 0 && m.piece[0].physical == 900 * MIB && m.piece[0].bytes == 2 * MIB);
   assert(m.offset[1] == 2 * MIB && m.piece[1].physical == 40 * MIB && m.piece[1].bytes == 2 * MIB + 64 * 1024);
   assert(m.offset[2] == 4 * MIB + 64 * 1024 && m.piece[2].physical == 7 * MIB && m.piece[2].bytes == 64 * 1024);

   /* A part of it, starting inside a run and ending inside another: offsets are the bound range's, physical addresses follow the offset. */
   m = (struct maps){.fail_at = 8};
   assert(radv_ps5_direct_map_va(VA_BASE, MIB + PAGE, 2 * MIB, guest_extent, NULL, map, &m));
   assert(m.count == 2 && m.bytes == 2 * MIB);
   assert(m.piece[0].physical == 901 * (int64_t)MIB + (int64_t)PAGE && m.piece[0].bytes == MIB - PAGE);
   assert(m.offset[1] == MIB - PAGE && m.piece[1].physical == 40 * MIB && m.piece[1].bytes == MIB + PAGE);

   /* A single run: one piece, the extent of memory that is one piece of guest RAM (a screen buffer). */
   m = (struct maps){.fail_at = 8};
   queries = 0;
   assert(radv_ps5_direct_map_va(VA_BASE + 2 * MIB, 0, 2 * MIB, guest_extent, NULL, map, &m));
   assert(m.count == 1 && m.piece[0].physical == 40 * MIB && m.piece[0].bytes == 2 * MIB && queries == 1);

   /* A hole behind the range (memory the server unmapped, or not direct memory) fails before anything is mapped past it; a refused map fails. */
   m = (struct maps){.fail_at = 8};
   assert(!radv_ps5_direct_map_va(VA_BASE, 0, guest_bytes + PAGE, guest_extent, NULL, map, &m));
   assert(m.bytes == 2 * MIB + 2 * MIB + 64 * 1024); /* the runs before the hole were handed over; the caller undoes them */
   m = (struct maps){.fail_at = 1};
   assert(!radv_ps5_direct_map_va(VA_BASE, 0, guest_bytes, guest_extent, NULL, map, &m));
   assert(m.count == 1);
   m = (struct maps){.fail_at = 8};
   assert(radv_ps5_direct_map_va(VA_BASE, 0, 0, guest_extent, NULL, map, &m) && m.count == 0); /* nothing to map */

   puts("PS5 RADV memory: free extents, scattered pieces, guest RAM behind an address passed");
   return 0;
}
