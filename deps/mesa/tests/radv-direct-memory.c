/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>

#include "radv_ps5_direct_ranges.h"
#include "radv_ps5_heap_budget.h"

#define MIB (UINT64_C(1) << 20)

static const struct radv_ps5_direct_piece holes[] = {
   {64 * MIB, 12 * MIB}, {96 * MIB, 16 * MIB}, {150 * MIB, 41 * MIB},
   {290 * MIB, 9 * MIB}, {322 * MIB, 13 * MIB},
};

static bool
find_hole(void *data, uint64_t start, uint64_t end, uint64_t alignment, struct radv_ps5_direct_piece *piece)
{
   (void)data;
   assert(alignment == RADV_PS5_PAGE_BYTES);
   *piece = (struct radv_ps5_direct_piece){0};
   for (unsigned i = 0; i < sizeof(holes) / sizeof(holes[0]); ++i) {
      const uint64_t base = (uint64_t)holes[i].physical;
      const uint64_t a = base > start ? base : start;
      const uint64_t b = radv_ps5_heap_min(base + holes[i].bytes, end);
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
   struct radv_ps5_direct_piece piece[3];
   unsigned count, fail_at;
   uint64_t bytes;
};

static bool
map(void *data, uint64_t offset, uint64_t bytes, int64_t physical)
{
   struct maps *m = data;
   assert(offset == m->bytes && m->count < 3);
   if (m->count == m->fail_at)
      return false;
   m->piece[m->count++] = (struct radv_ps5_direct_piece){physical, bytes};
   m->bytes += bytes;
   return true;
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
   assert(!complete && total > 0 && total <= RADV_PS5_MAX_DIRECT_PIECES * RADV_PS5_PAGE_BYTES);

   const struct radv_ps5_direct_piece pieces[] = {{96 * MIB, 16 * MIB}, {150 * MIB, 41 * MIB}, {64 * MIB, 12 * MIB}};
   struct maps m = {.fail_at = 3};
   assert(radv_ps5_direct_map_range(pieces, 3, 12 * MIB, 48 * MIB, map, &m));
   assert(m.count == 3 && m.bytes == 48 * MIB);
   assert(m.piece[0].physical == 108 * MIB && m.piece[0].bytes == 4 * MIB);
   assert(m.piece[1].physical == 150 * MIB && m.piece[1].bytes == 41 * MIB);
   assert(m.piece[2].physical == 64 * MIB && m.piece[2].bytes == 3 * MIB);
   m = (struct maps){.fail_at = 1};
   assert(!radv_ps5_direct_map_range(pieces, 3, 12 * MIB, 48 * MIB, map, &m));
   assert(m.count == 1 && m.bytes == 4 * MIB);
   m = (struct maps){.fail_at = 3};
   assert(!radv_ps5_direct_map_range(pieces, 3, 80 * MIB, 20 * MIB, map, &m));
   assert(m.count == 0);

   const struct radv_ps5_heap_bytes empty = {0};
   const struct radv_ps5_heap_bytes size = radv_ps5_heap_sizes(6912 * MIB, (11712 - 6144) * MIB, true);
   assert(size.local == 4608 * MIB && size.gtt == 960 * MIB);
   struct radv_ps5_heap_bytes fixed = radv_ps5_heap_sizes(6912 * MIB, 0, true);
   assert(fixed.local == RADV_PS5_PAGE_BYTES && fixed.gtt == RADV_PS5_PAGE_BYTES);
   fixed = radv_ps5_heap_sizes(6912 * MIB, (11712 - 6144) * MIB, false);
   assert(fixed.local == 5568 * MIB && fixed.gtt == 0);
   const struct radv_ps5_heap_bytes usage = {.local = 2600 * MIB, .gtt = 230 * MIB};
   struct radv_ps5_heap_bytes budget = radv_ps5_heap_budgets(size, usage, 33 * MIB);
   assert(budget.local == usage.local && budget.gtt == usage.gtt);
   budget = radv_ps5_heap_budgets(size, empty, 33 * MIB);
   assert(budget.local == 1 && budget.gtt == 1); /* No usage attributed from another instance. */
   budget = radv_ps5_heap_budgets(size, (struct radv_ps5_heap_bytes){size.local, 128 * MIB}, 328 * MIB);
   assert(budget.local == size.local && budget.gtt == 392 * MIB);
   for (uint64_t largest = 0; largest < 5000 * MIB; largest += 13 * MIB + 79) {
      budget = radv_ps5_heap_budgets(size, usage, largest);
      assert(budget.local >= usage.local && budget.local <= size.local);
      assert(budget.gtt >= usage.gtt && budget.gtt <= size.gtt);
      const uint64_t headroom = largest > 64 * MIB ? largest - 64 * MIB : 0;
      assert(budget.local + budget.gtt - usage.local - usage.gtt <= headroom);
   }
   puts("PS5 RADV memory: sampled extents, scattered range mapping and heap budget passed");
   return 0;
}
