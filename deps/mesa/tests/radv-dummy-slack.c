/* SPDX-License-Identifier: MIT */
/* Patch 0095 host test: the slack ledger (radv_ps5_dummy_slack.h) against a page-by-page model of the device-memory region.
 *
 *   gcc -std=gnu11 -Wall -Wextra -I<mesa>/src/amd/vulkan/winsys/ps5 deps/mesa/tests/radv-dummy-slack.c -o radv-dummy-slack && ./radv-dummy-slack
 *
 * The model keeps one state per 16 KiB page: unmapped, buffer, slack dummy (what the ledger maps), granule dummy (what patch 0094's backfill maps). Every
 * mapping the ledger asks for must land on unmapped pages, every unmapping must remove exactly slack-dummy pages, and after every operation the ledger, the
 * counters and the page states must agree with the live buffers: the slack of each live buffer is backed from the end of the buffer to the end of its last
 * granule and nowhere else, and a free granule holds no slack. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "radv_ps5_dummy_slack.h"

#define GRANULES 48u
#define PAGES_PER_GRANULE (RADV_PS5_LARGE_BYTES / RADV_PS5_PAGE_BYTES)
#define BASE UINT64_C(0x4000000000)
#define MAX_BOS 64u

enum page_state { UNMAPPED = 0, BUFFER, SLACK, GRANULE_DUMMY };

static uint8_t pages[GRANULES * PAGES_PER_GRANULE];
static uint8_t granule_used[GRANULES];
static unsigned map_calls, unmap_calls;
static int fail_next_map;

static uint64_t
page_of(uint64_t va)
{
   assert(va >= BASE && (va - BASE) % RADV_PS5_PAGE_BYTES == 0);
   return (va - BASE) / RADV_PS5_PAGE_BYTES;
}

/* The page holding an address (a read is 4 KiB-granular; the mappings are 16 KiB). */
static uint64_t
page_at(uint64_t va)
{
   assert(va >= BASE);
   return (va - BASE) / RADV_PS5_PAGE_BYTES;
}

static bool
model_map(void *ctx, uint64_t va, uint64_t bytes)
{
   (void)ctx;
   map_calls++;
   if (fail_next_map) {
      fail_next_map = 0;
      return false;
   }
   assert(bytes && bytes % RADV_PS5_PAGE_BYTES == 0);
   for (uint64_t p = page_of(va); p < page_of(va) + bytes / RADV_PS5_PAGE_BYTES; p++) {
      assert(p < sizeof(pages));
      assert(pages[p] == UNMAPPED); /* a fixed map over a buffer or over the dummy would be a bug of the ledger */
      pages[p] = SLACK;
   }
   return true;
}

static void
model_unmap(void *ctx, uint64_t va, uint64_t bytes)
{
   (void)ctx;
   unmap_calls++;
   for (uint64_t p = page_of(va); p < page_of(va) + bytes / RADV_PS5_PAGE_BYTES; p++) {
      assert(p < sizeof(pages));
      assert(pages[p] == SLACK); /* only slack is ever unmapped by the ledger */
      pages[p] = UNMAPPED;
   }
}

static const struct radv_ps5_slack_ops ops = {.map = model_map, .unmap = model_unmap};
static uint8_t units[GRANULES];
static struct radv_ps5_slack ledger = {.units = units, .base = BASE, .granules = GRANULES};

struct bo {
   bool live;
   uint32_t first, count;
   uint64_t bytes;
   bool slack_failed;
};
static struct bo bos[MAX_BOS];

static uint32_t
take(uint32_t count)
{
   for (uint32_t start = 0; start + count <= GRANULES; start++) {
      bool free_run = true;
      for (uint32_t i = 0; i < count; i++)
         free_run &= !granule_used[start + i];
      if (free_run) {
         memset(&granule_used[start], 1, count);
         return start;
      }
   }
   return UINT32_MAX;
}

/* Like radv_ps5_memory_alloc_bo: granules taken, the buffer's pages mapped (replacing the dummy of a freed granule, which the real code does with a fixed map), the slack filled. */
static int
place(uint64_t bytes)
{
   const uint32_t count = (uint32_t)((bytes + RADV_PS5_LARGE_BYTES - 1) / RADV_PS5_LARGE_BYTES);
   const uint32_t first = take(count);
   if (first == UINT32_MAX)
      return -1;
   /* radv_ps5_dummy_prepare: the slack of granules just taken is dropped before anything is mapped there (normally none is left). */
   radv_ps5_slack_drop(&ledger, &ops, first, count);
   for (uint32_t g = first; g < first + count; g++)
      for (uint64_t p = 0; p < PAGES_PER_GRANULE; p++) {
         uint8_t *s = &pages[(uint64_t)g * PAGES_PER_GRANULE + p];
         assert(*s == UNMAPPED || *s == GRANULE_DUMMY);
         *s = UNMAPPED;
      }
   for (uint64_t p = 0; p < bytes / RADV_PS5_PAGE_BYTES; p++)
      pages[(uint64_t)first * PAGES_PER_GRANULE + p] = BUFFER;
   const bool ok = radv_ps5_slack_fill(&ledger, &ops, first, count, bytes);
   for (unsigned i = 0; i < MAX_BOS; i++)
      if (!bos[i].live) {
         bos[i] = (struct bo){.live = true, .first = first, .count = count, .bytes = bytes, .slack_failed = !ok};
         return (int)i;
      }
   assert(!"bo table full");
   return -1;
}

/* Like radv_ps5_memory_free: the buffer unmapped, then radv_ps5_va_release: slack dropped, the dummy takes the whole granules, the granules go back. */
static void
release(int i)
{
   struct bo *b = &bos[i];
   assert(b->live);
   for (uint64_t p = 0; p < b->bytes / RADV_PS5_PAGE_BYTES; p++) {
      assert(pages[(uint64_t)b->first * PAGES_PER_GRANULE + p] == BUFFER);
      pages[(uint64_t)b->first * PAGES_PER_GRANULE + p] = UNMAPPED;
   }
   radv_ps5_slack_drop(&ledger, &ops, b->first, b->count);
   for (uint32_t g = b->first; g < b->first + b->count; g++) {
      for (uint64_t p = 0; p < PAGES_PER_GRANULE; p++) {
         assert(pages[(uint64_t)g * PAGES_PER_GRANULE + p] == UNMAPPED); /* nothing is left for the backfill to trip over */
         pages[(uint64_t)g * PAGES_PER_GRANULE + p] = GRANULE_DUMMY;
      }
      granule_used[g] = 0;
   }
   b->live = false;
}

static void
check(void)
{
   uint64_t expect_live = 0;
   bool owned[GRANULES] = {0};
   for (unsigned i = 0; i < MAX_BOS; i++) {
      const struct bo *b = &bos[i];
      if (!b->live)
         continue;
      for (uint32_t g = b->first; g < b->first + b->count; g++)
         owned[g] = true;
      const uint64_t len = radv_ps5_slack_bytes(b->bytes);
      const uint32_t last = b->first + b->count - 1;
      const uint64_t slack_first = (uint64_t)last * PAGES_PER_GRANULE + (PAGES_PER_GRANULE - len / RADV_PS5_PAGE_BYTES);
      for (uint64_t p = 0; p < b->bytes / RADV_PS5_PAGE_BYTES; p++)
         assert(pages[(uint64_t)b->first * PAGES_PER_GRANULE + p] == BUFFER);
      /* pages between the buffer end and the slack (none: the slack starts at the buffer end) and the slack itself */
      assert(slack_first == (uint64_t)b->first * PAGES_PER_GRANULE + b->bytes / RADV_PS5_PAGE_BYTES || !len);
      for (uint64_t p = slack_first; len && p < (uint64_t)(last + 1) * PAGES_PER_GRANULE; p++)
         assert(pages[p] == (b->slack_failed ? UNMAPPED : SLACK));
      if (len && !b->slack_failed) {
         assert(units[last] == len / RADV_PS5_PAGE_BYTES);
         expect_live += len;
      } else {
         assert(units[last] == 0);
      }
   }
   for (uint32_t g = 0; g < GRANULES; g++) {
      if (!owned[g]) {
         assert(!units[g]); /* a free granule holds no slack */
         for (uint64_t p = 0; p < PAGES_PER_GRANULE; p++)
            assert(pages[(uint64_t)g * PAGES_PER_GRANULE + p] != SLACK && pages[(uint64_t)g * PAGES_PER_GRANULE + p] != BUFFER);
      }
   }
   assert(ledger.live == expect_live);
   unsigned entries = 0;
   for (uint32_t g = 0; g < GRANULES; g++)
      entries += units[g] != 0;
   assert(ledger.maps - ledger.drops == entries); /* every slack mapping made and not yet removed is recorded exactly once */
}

int
main(void)
{
   /* sizes */
   assert(radv_ps5_slack_bytes(0x4000) == RADV_PS5_LARGE_BYTES - 0x4000);
   assert(radv_ps5_slack_bytes(0xb0000) == RADV_PS5_LARGE_BYTES - 0xb0000); /* the SotTR texture: 1344 KiB behind a 704 KiB buffer */
   assert(radv_ps5_slack_bytes(RADV_PS5_LARGE_BYTES) == 0);
   assert(radv_ps5_slack_bytes(3 * RADV_PS5_LARGE_BYTES / 2) == RADV_PS5_LARGE_BYTES / 2);
   assert(RADV_PS5_LARGE_BYTES / RADV_PS5_PAGE_BYTES - 1 <= 255); /* the largest slack fits the ledger's byte */

   /* the faulting shape: a read at granule + 0xff000 of a 704 KiB buffer lands in backed slack */
   int a = place(0xb0000);
   check();
   assert(a >= 0 && ledger.maps == 1 && ledger.live == RADV_PS5_LARGE_BYTES - 0xb0000);
   assert(pages[page_at(BASE + (uint64_t)bos[a].first * RADV_PS5_LARGE_BYTES + 0xff000)] == SLACK);
   assert(pages[page_at(BASE + (uint64_t)bos[a].first * RADV_PS5_LARGE_BYTES + 0xaf000)] == BUFFER);
   assert(pages[page_at(BASE + (uint64_t)bos[a].first * RADV_PS5_LARGE_BYTES + 0x1ff000)] == SLACK);

   /* a multiple of the granule has none; a buffer of more than one granule has it in the last only */
   int b = place(2 * RADV_PS5_LARGE_BYTES);
   int c = place(3 * RADV_PS5_LARGE_BYTES / 2 + 0x4000);
   check();
   assert(ledger.maps == 2 && units[bos[b].first] == 0 && units[bos[b].first + 1] == 0);
   assert(units[bos[c].first] == 0 && units[bos[c].first + 1] == (RADV_PS5_LARGE_BYTES / 2 - 0x4000) / RADV_PS5_PAGE_BYTES);

   /* release: slack dropped before the granule is backfilled, counters given back, the freed granule is reused by a larger buffer with no slack left behind */
   const unsigned unmaps_before = unmap_calls;
   const uint32_t freed_first = bos[a].first;
   release(a);
   check();
   assert(unmap_calls == unmaps_before + 1 && ledger.drops == 1 && ledger.live == RADV_PS5_LARGE_BYTES / 2 - 0x4000);
   int d = place(RADV_PS5_LARGE_BYTES); /* takes the freed granule */
   check();
   assert(bos[d].first == freed_first && units[freed_first] == 0);
   release(d);
   release(b);
   release(c);
   check();
   assert(ledger.live == 0 && ledger.maps == ledger.drops);

   /* a failed slack mapping leaves the buffer as it was before the ledger: unmapped slack, a failure counted, nothing to drop later */
   fail_next_map = 1;
   int e = place(0x10000);
   check();
   assert(bos[e].slack_failed && ledger.failures == 1 && ledger.live == 0 && units[bos[e].first] == 0);
   const unsigned unmaps_e = unmap_calls;
   release(e);
   check();
   assert(unmap_calls == unmaps_e);

   /* a buffer whose granule count is not its bytes rounded up (the balloon path), and a buffer outside the region, get none */
   const uint64_t maps_before = ledger.maps;
   assert(radv_ps5_slack_fill(&ledger, &ops, 0, 3, RADV_PS5_LARGE_BYTES + 0x4000));
   assert(radv_ps5_slack_fill(&ledger, &ops, GRANULES, 1, 0x4000));
   assert(radv_ps5_slack_fill(&ledger, &ops, GRANULES - 1, 2, RADV_PS5_LARGE_BYTES + 0x4000));
   assert(radv_ps5_slack_fill(&ledger, &ops, 0, 0, 0x4000));
   assert(ledger.maps == maps_before);

   /* filling twice maps once */
   int f = place(0x20000);
   assert(radv_ps5_slack_fill(&ledger, &ops, bos[f].first, bos[f].count, bos[f].bytes));
   check();
   assert(ledger.maps == maps_before + 1);
   release(f);

   /* a placement into granules that still held slack (a release that skipped the ledger would leave this): prepare drops it, then the plain placement is accepted */
   int g = place(0x30000);
   const uint32_t gfirst = bos[g].first;
   for (uint64_t p = 0; p < bos[g].bytes / RADV_PS5_PAGE_BYTES; p++)
      pages[(uint64_t)gfirst * PAGES_PER_GRANULE + p] = UNMAPPED; /* buffer gone, slack still mapped and recorded */
   granule_used[gfirst] = 0;
   bos[g].live = false;
   const uint64_t live_g = ledger.live;
   int h = place(RADV_PS5_LARGE_BYTES - 0x4000);
   check();
   assert(bos[h].first == gfirst && ledger.live == live_g - (RADV_PS5_LARGE_BYTES - 0x30000) + 0x4000);
   release(h);

   /* random placements and releases with failing maps */
   srand(95);
   int live[MAX_BOS];
   unsigned nlive = 0;
   for (unsigned step = 0; step < 20000; step++) {
      if (nlive && (rand() % 100 < 45 || nlive >= 20)) {
         const unsigned k = (unsigned)rand() % nlive;
         release(live[k]);
         live[k] = live[--nlive];
      } else {
         const uint64_t bytes = RADV_PS5_PAGE_BYTES * (1 + (uint64_t)rand() % (3 * PAGES_PER_GRANULE));
         fail_next_map = rand() % 20 == 0;
         const int n = place(bytes);
         fail_next_map = 0;
         if (n >= 0)
            live[nlive++] = n;
      }
      check();
   }
   while (nlive)
      release(live[--nlive]);
   check();
   assert(ledger.live == 0 && ledger.maps == ledger.drops);
   for (unsigned i = 0; i < GRANULES; i++)
      assert(!units[i] && !granule_used[i]);

   printf("PS5 RADV dummy slack: sizes, fill, drop, reuse, failed map, out-of-range and a 20000-step random placement run passed (%u maps, %u unmaps)\n", map_calls, unmap_calls);
   return 0;
}
