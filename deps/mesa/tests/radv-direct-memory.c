/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>

#include "radv_ps5_direct_ranges.h"
#include "radv_ps5_heap_budget.h"
#include "radv_ps5_direct_budget.h"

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
   *piece = (struct radv_ps5_direct_piece){start + alignment, alignment};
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

int
main(void)
{
   bool complete;
   assert(radv_ps5_gpu_capacity(11712 * MIB, 5120 * MIB) == 6144 * MIB);
   assert(radv_ps5_gpu_capacity(11712 * MIB, 7000 * MIB) == 4712 * MIB);
   assert(radv_ps5_gpu_capacity(3000 * MIB, 7000 * MIB) == 0);
   assert(radv_ps5_gpu_capacity(11712 * MIB, 0) == 6144 * MIB);
   const struct radv_ps5_heap_bytes title = radv_ps5_heap_sizes(
      8448 * MIB, radv_ps5_gpu_capacity(11712 * MIB, 5120 * MIB), true);
   assert(title.local == 5632 * MIB && title.gtt == 512 * MIB);
   /* Two VkDevices share a physical Direct quota, including replay and
    * fragmented pieces; borrowed SHM or aliases consume none of it. */
   const uint64_t physical_cap = radv_ps5_direct_budget_bytes(11712 * MIB, 5120 * MIB);
   assert(physical_cap == 6080 * MIB);
   assert(radv_ps5_direct_budget_bytes(11712 * MIB, 7000 * MIB) == 4200 * MIB);
   assert(radv_ps5_direct_budget_bytes(3000 * MIB, 7000 * MIB) == 0);
   assert(radv_ps5_direct_budget_bytes(11712 * MIB, 0) == 6144 * MIB);
   uint64_t physically_owned = 3000 * MIB; /* Device A */
   assert(radv_ps5_direct_budget_admits(physically_owned, 3080 * MIB, physical_cap));
   physically_owned += 3080 * MIB; /* Device B reaches the single title cap. */
   assert(!radv_ps5_direct_budget_admits(physically_owned, RADV_PS5_PAGE_BYTES, physical_cap));
   physically_owned -= 80 * MIB; /* Native release, after the last direct owner. */
   assert(radv_ps5_direct_budget_admits(physically_owned, 80 * MIB, physical_cap));
   assert(!radv_ps5_direct_budget_admits(UINT64_MAX, 1, physical_cap));
   uint64_t total = radv_ps5_direct_free_total(1000 * MIB, find_hole, NULL, &complete);
   assert(complete && total == 91 * MIB); /* largest is 41 MiB */
   /* The old 64-piece diagnostic understated free space after page tables
    * fragmented the pool into many free runs. */
   total = radv_ps5_direct_free_total(200 * RADV_PS5_PAGE_BYTES, find_page, NULL, &complete);
   assert(complete && total == 100 * RADV_PS5_PAGE_BYTES);
   total = radv_ps5_direct_free_total(0, find_hole, NULL, &complete);
   assert(complete && !total);
   total = radv_ps5_direct_free_total(1000 * MIB, find_page, NULL, &complete);
   assert(!complete && total > 0 && total <= RADV_PS5_MAX_FREE_PIECES * RADV_PS5_PAGE_BYTES);

   struct fragmented f = {.fail_at = 2};
   struct radv_ps5_direct_piece acquired[RADV_PS5_MAX_DIRECT_PIECES];
   const uint64_t request = 704 * 1024; /* Act 1→2: largest contiguous extent was 576 KiB. */
   unsigned count;
   assert(small_holes[0].bytes < request && request < RADV_PS5_LARGE_BYTES);
   assert(radv_ps5_direct_claim_pieces(request, 4 * MIB, 64 * 1024, find_small_hole, claim_small_hole,
                                     &f, acquired, &count));
   assert(count == 2 && acquired[0].bytes == 576 * 1024 && acquired[1].bytes == 128 * 1024);
   struct maps small_maps = {.fail_at = 3};
   assert(radv_ps5_direct_map_range(acquired, count, 0, request, map, &small_maps));
   assert(small_maps.count == 2 && small_maps.bytes == request);
   f = (struct fragmented){.fail_at = 1};
   assert(!radv_ps5_direct_claim_pieces(request, 4 * MIB, 64 * 1024, find_small_hole, claim_small_hole,
                                      &f, acquired, &count));
   assert(count == 1 && acquired[0].physical == small_holes[0].physical);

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
   puts("PS5 RADV memory: sampled extents, scattered range mapping and title-wide physical budget passed");
   return 0;
}
