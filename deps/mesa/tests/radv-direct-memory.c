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

static uint64_t last_alignment;

/* The pool as the 2026-12-18 Borderlands 4 crash found it: no free extent above 2 MiB. */
static bool
find_two_mib(void *data, uint64_t start, uint64_t end, uint64_t alignment, struct radv_ps5_direct_piece *piece)
{
   (void)data; (void)start; (void)end; (void)alignment;
   *piece = (struct radv_ps5_direct_piece){64 * MIB, 2 * MIB};
   return true;
}

static bool
find_hole(void *data, uint64_t start, uint64_t end, uint64_t alignment, struct radv_ps5_direct_piece *piece)
{
   (void)data;
   assert(alignment == RADV_PS5_PAGE_BYTES || alignment == RADV_PS5_LARGE_BYTES);
   last_alignment = alignment;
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

/* 200 one-page holes, 1 MiB apart, around one 3000 MiB hole in the middle of them. */
static bool
find_shredded(void *data, uint64_t start, uint64_t end, uint64_t alignment, struct radv_ps5_direct_piece *piece)
{
   (void)data;
   *piece = (struct radv_ps5_direct_piece){0};
   for (unsigned i = 0; i <= 200; ++i) {
      const uint64_t base = i == 200 ? 1024 * MIB : (i < 100 ? i * MIB : 4024 * MIB + (i - 100) * MIB / 2);
      const uint64_t bytes = i == 200 ? 3000 * MIB : RADV_PS5_PAGE_BYTES;
      const uint64_t a = base > start ? base : start;
      const uint64_t b = radv_ps5_heap_min(base + bytes, end);
      if (a < b && b - a >= alignment && b - a > piece->bytes)
         *piece = (struct radv_ps5_direct_piece){(int64_t)a, b - a};
   }
   return piece->bytes != 0;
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
   uint64_t total = radv_ps5_direct_free_total(1000 * MIB, find_hole, NULL, &complete);
   assert(complete && total == 91 * MIB); /* largest is 41 MiB */
   total = radv_ps5_direct_free_total(0, find_hole, NULL, &complete);
   assert(complete && !total);
   total = radv_ps5_direct_free_total(1000 * MIB, find_page, NULL, &complete);
   assert(!complete && total > 0 && total <= RADV_PS5_WALK_QUERIES * RADV_PS5_PAGE_BYTES);
   /* A shredded pool with its big extents above the shreds: more pieces on each side than the old walk had queries.  The walk finishes and is exact. */
   total = radv_ps5_direct_free_total(4096 * MIB, find_shredded, NULL, &complete);
   assert(complete && total == 200 * RADV_PS5_PAGE_BYTES + 3000 * MIB);

   /* gpud routes a host-visible Venus allocation to a direct BO only when one extent can hold it: a BO the pool cannot place spills or balloons, and
    * neither can be exported as a direct blob. */
   assert(radv_ps5_direct_fits(1000 * MIB, find_hole, NULL, 41 * MIB, RADV_PS5_PAGE_BYTES));
   assert(last_alignment == RADV_PS5_LARGE_BYTES);                          /* 2 MiB and larger are placed on a 2 MiB boundary, as the allocation is */
   assert(!radv_ps5_direct_fits(1000 * MIB, find_hole, NULL, 41 * MIB + 1, RADV_PS5_PAGE_BYTES)); /* rounded up to the page: one page over the extent */
   assert(radv_ps5_direct_fits(1000 * MIB, find_hole, NULL, MIB, RADV_PS5_PAGE_BYTES));
   assert(last_alignment == RADV_PS5_PAGE_BYTES);
   assert(!radv_ps5_direct_fits(1000 * MIB, find_hole, NULL, 0, RADV_PS5_PAGE_BYTES));
   assert(!radv_ps5_direct_fits(0, find_hole, NULL, RADV_PS5_PAGE_BYTES, RADV_PS5_PAGE_BYTES)); /* nothing free */
   assert(!radv_ps5_direct_fits(12280922112ull, find_two_mib, NULL, 8 * MIB, RADV_PS5_PAGE_BYTES)); /* the refused 8 MiB blob */
   assert(radv_ps5_direct_fits(12280922112ull, find_two_mib, NULL, 2 * MIB, RADV_PS5_PAGE_BYTES));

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
   assert(size.local == 4608 * MIB && size.gtt == 5568 * MIB);   /* GTT advertises the whole title capacity */
   struct radv_ps5_heap_bytes fixed = radv_ps5_heap_sizes(6912 * MIB, 0, true);
   assert(fixed.local == RADV_PS5_PAGE_BYTES && fixed.gtt == RADV_PS5_PAGE_BYTES);
   fixed = radv_ps5_heap_sizes(6912 * MIB, (11712 - 6144) * MIB, false);
   assert(fixed.local == 5568 * MIB && fixed.gtt == 0);
   const struct radv_ps5_heap_bytes usage = {.local = 2600 * MIB, .gtt = 230 * MIB};
   struct radv_ps5_heap_bytes budget = radv_ps5_heap_budgets(size, usage, 33 * MIB, 0);
   assert(budget.local == usage.local && budget.gtt == usage.gtt);
   budget = radv_ps5_heap_budgets(size, empty, 33 * MIB, 0);
   assert(budget.local == 1 && budget.gtt == 1); /* No usage attributed from another instance. */
   budget = radv_ps5_heap_budgets(size, (struct radv_ps5_heap_bytes){size.local, 128 * MIB}, 328 * MIB, 0);
   assert(budget.local == size.local && budget.gtt == 392 * MIB);
   /* Groups the guest's balloon lent are in usage already and add no headroom: only the free direct pool does. */
   budget = radv_ps5_heap_budgets(size, (struct radv_ps5_heap_bytes){usage.local + 64 * MIB, usage.gtt}, 33 * MIB, 0);
   assert(budget.local == usage.local + 64 * MIB && budget.gtt == usage.gtt);
   assert(budget.local <= size.local && budget.gtt <= size.gtt);
   for (uint64_t largest = 0; largest < 5000 * MIB; largest += 13 * MIB + 79) {
      budget = radv_ps5_heap_budgets(size, usage, largest, 0);
      assert(budget.local >= usage.local && budget.local <= size.local);
      assert(budget.gtt >= usage.gtt && budget.gtt <= size.gtt);
      const uint64_t headroom = largest > 64 * MIB ? largest - 64 * MIB : 0;
      assert(budget.local + budget.gtt - usage.local - usage.gtt <= headroom);
   }

   /* The heap sizes of a device created now: what the pool has beyond the donated RAM, and no more than is free this moment.  The 2026-12-18 Borderlands 4
    * run: pool 12280922112, guest 8192 MiB, configured 3840 MiB, 1962 MiB free when the game's instance was created (2560 local / 3520 GTT advertised). */
   const uint64_t pool = 12280922112ull, donated = 8192 * MIB;
   assert(radv_ps5_heap_capacity(pool, donated, 4000 * MIB) == (pool - donated));          /* plenty free: the static capacity (3520 MiB) stands */
   assert(radv_ps5_heap_capacity(pool, donated, 1962 * MIB) == 1962 * MIB);                /* the desktop already holds the rest */
   assert(radv_ps5_heap_capacity(pool, donated, 0) == pool - donated);                     /* a failed query is not an empty pool */
   assert(radv_ps5_heap_capacity(pool, donated, 1) == RADV_PS5_PAGE_BYTES);               /* never below one page */
   assert(radv_ps5_heap_capacity(pool, pool + 1, 500 * MIB) == RADV_PS5_PAGE_BYTES);       /* donated beyond the pool (the caller clamps; no underflow here either) */
   assert(radv_ps5_heap_capacity(pool, pool, 500 * MIB) == RADV_PS5_PAGE_BYTES);           /* the whole pool donated: one page, never zero */
   struct radv_ps5_heap_bytes live = radv_ps5_heap_sizes(3840 * MIB, radv_ps5_heap_capacity(pool, donated, 1962 * MIB), true);
   struct radv_ps5_heap_bytes stat = radv_ps5_heap_sizes(3840 * MIB, radv_ps5_heap_capacity(pool, donated, 0), true);
   assert(stat.local == 2560 * MIB && stat.gtt == 3520 * MIB);                            /* what the game was told */
   assert(live.local <= 1962 * MIB && live.gtt <= 1962 * MIB && live.local > 1900 * MIB); /* what was there */
   /* The budget counts every free extent, not the one a 2 MiB-aligned allocation would take: a fragmented pool (3 MiB largest, 400 MiB in pieces) is not 0. */
   budget = radv_ps5_heap_budgets(live, (struct radv_ps5_heap_bytes){0}, 464 * MIB, 0);
   assert(budget.local + budget.gtt == 400 * MIB);                                         /* 464 free - the 64 MiB reserve, in the same pool */
   /* The guest's balloon as system RAM: capacity in the GTT-like heap, headroom in its budget, counted once. */
   {
      const uint64_t cap = radv_ps5_balloon_capacity(10240 * MIB);
      assert(cap == 6144 * MIB);                                   /* 60 % of the guest's RAM: the core's cap while the GPU is starved (BALLOON_MAX_PCT_STARVED) */
      const struct radv_ps5_heap_bytes split_size = {.local = 2560 * MIB, .gtt = 3520 * MIB};
      struct radv_ps5_heap_bytes sized = radv_ps5_heap_sizes_balloon(split_size, cap);
      assert(sized.local == split_size.local + cap && sized.gtt == split_size.gtt + cap);   /* DEVICE_LOCAL is the pool plus what the balloon serves, as the GTT-like heap */
      sized = radv_ps5_heap_sizes_balloon((struct radv_ps5_heap_bytes){.local = 3000 * MIB}, cap);
      assert(sized.local == 3000 * MIB + cap && sized.gtt == 0);   /* unified: the only heap */
      sized = radv_ps5_heap_sizes_balloon(split_size, cap);
      /* headroom: the capacity not on loan, whatever the balloon holds now (the guest supplies the pages when a buffer asks), never negative */
      assert(radv_ps5_balloon_headroom_of(cap, 0, UINT64_MAX) == cap);                           /* a core that does not say: the capacity, as before */
      assert(radv_ps5_balloon_headroom_of(cap, 272 * MIB, UINT64_MAX) == cap - 272 * MIB);
      assert(radv_ps5_balloon_headroom_of(cap, cap, UINT64_MAX) == 0 && radv_ps5_balloon_headroom_of(cap, cap + MIB, UINT64_MAX) == 0 &&
             radv_ps5_balloon_headroom_of(0, 0, UINT64_MAX) == 0);
      assert(radv_ps5_balloon_headroom_of(cap, 0, 3000 * MIB) == 3000 * MIB);                    /* what the guest can back, not what it has RAM for */
      assert(radv_ps5_balloon_headroom_of(cap, 0, 360 * MIB) == RADV_PS5_BALLOON_MIN_PROMISE);   /* never less than the promise a starting title needs */
      assert(radv_ps5_balloon_headroom_of(cap, cap - 100 * MIB, 0) == 100 * MIB);                /* ... within the capacity */
      /* the budget: the pool's headroom as before, the balloon's on top in the GTT-like heap */
      const struct radv_ps5_heap_bytes u = {.local = 1000 * MIB, .gtt = 200 * MIB};
      const struct radv_ps5_heap_bytes plain = radv_ps5_heap_budgets(sized, u, 600 * MIB, 0);
      const struct radv_ps5_heap_bytes with = radv_ps5_heap_budgets(sized, u, 600 * MIB, 512 * MIB);
      assert(with.local == plain.local + 512 * MIB && with.gtt == plain.gtt + 512 * MIB);
      /* no double count: a 128 MiB buffer is lent (usage up 128 MiB in the GTT heap, headroom down 128 MiB): the budget does not move */
      const uint64_t before = radv_ps5_balloon_headroom_of(cap, 0, UINT64_MAX);
      const uint64_t after = radv_ps5_balloon_headroom_of(cap, 128 * MIB, UINT64_MAX);
      assert(before - after == 128 * MIB);
      const struct radv_ps5_heap_bytes b0 = radv_ps5_heap_budgets(sized, u, 600 * MIB, before);
      const struct radv_ps5_heap_bytes b1 = radv_ps5_heap_budgets(sized, (struct radv_ps5_heap_bytes){u.local, u.gtt + 128 * MIB}, 600 * MIB, after);
      assert(b0.gtt == b1.gtt);                                                   /* the heap the buffer was placed in: usage up what headroom is down, the budget does not move */
      assert(b0.local == b1.local + 128 * MIB);                                   /* the other heap shares the balloon: it lost what was lent */
      /* never above the heap size, whatever the balloon holds */
      const struct radv_ps5_heap_bytes full = radv_ps5_heap_budgets(sized, (struct radv_ps5_heap_bytes){u.local, sized.gtt - 10 * MIB}, 600 * MIB, cap);
      assert(full.gtt <= sized.gtt && full.local <= sized.local);
      /* unified heaps: the balloon extends the only heap */
      const struct radv_ps5_heap_bytes one = radv_ps5_heap_sizes_balloon((struct radv_ps5_heap_bytes){.local = 3000 * MIB}, cap);
      const struct radv_ps5_heap_bytes ub = radv_ps5_heap_budgets(one, (struct radv_ps5_heap_bytes){.local = 1000 * MIB}, 600 * MIB, 512 * MIB);
      assert(ub.gtt == 0 || ub.gtt == 1);
      assert(ub.local == 1000 * MIB + 536 * MIB + 512 * MIB);
   }
   puts("PS5 RADV memory: sampled extents, scattered range mapping and heap budget passed");
   return 0;
}
