/* SPDX-License-Identifier: MIT */
/* Patch 0105 host test: the sparse zero block scrub (radv_ps5_prt_zero.h).
 *
 *   gcc -std=gnu11 -Wall -Wextra -pthread -I<mesa>/src/amd/vulkan/winsys/ps5 deps/mesa/tests/radv-prt-zero.c -o radv-prt-zero && ./radv-prt-zero
 *
 * Models the block as a 2 MiB buffer the "GPU" writes into at random 4 KiB pages between scrubs. After every scrub the whole block must be zero, the
 * returned count must be exactly the pages written since the last one (a page written twice counts once), a scrub of a clean block must not write back,
 * and the cache flush must bracket the read (drop the CPU's lines before it, write back after it only when something was zeroed). The due-check must
 * let one caller through per interval even when several race for it. */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "radv_ps5_prt_zero.h"

static unsigned flushes;
static void
flush_model(const void *address, size_t bytes)
{
   (void)address;
   assert(bytes == RADV_PS5_PRT_ZERO_BYTES);
   flushes++;
}

static uint64_t
rng(void)
{
   static uint64_t s = UINT64_C(0x9e3779b97f4a7c15);
   s ^= s << 13;
   s ^= s >> 7;
   s ^= s << 17;
   return s;
}

static void
check_zero(const uint8_t *block)
{
   for (uint64_t i = 0; i < RADV_PS5_PRT_ZERO_BYTES; i++)
      assert(block[i] == 0);
}

static atomic_uint_fast64_t race_last;
static atomic_uint race_winners;

static void *
racer(void *arg)
{
   (void)arg;
   if (radv_ps5_prt_zero_scrub_due(1000, &race_last, 100))
      atomic_fetch_add(&race_winners, 1);
   return NULL;
}

int
main(void)
{
   uint8_t *const block = calloc(1, RADV_PS5_PRT_ZERO_BYTES);
   assert(block);
   const uint64_t pages = RADV_PS5_PRT_ZERO_BYTES / RADV_PS5_PRT_ZERO_PAGE;

   /* Clean block: nothing zeroed, one flush (the read's), none after. */
   flushes = 0;
   assert(radv_ps5_prt_zero_scrub(block, RADV_PS5_PRT_ZERO_BYTES, flush_model) == 0);
   assert(flushes == 1);

   /* The fault that stopped the GPU: a write at the last page of a 1 MiB window and the first byte of another. */
   block[0xff000 + 0xfff] = 0x5a;
   block[0x100000] = 1;
   flushes = 0;
   assert(radv_ps5_prt_zero_scrub(block, RADV_PS5_PRT_ZERO_BYTES, flush_model) == 2);
   assert(flushes == 2);
   check_zero(block);

   /* Writes into the first and the last byte of the block, and a word in the middle of a page. */
   block[0] = 0xff;
   block[RADV_PS5_PRT_ZERO_BYTES - 1] = 0xff;
   block[0x1234] = 0xff;
   assert(radv_ps5_prt_zero_scrub(block, RADV_PS5_PRT_ZERO_BYTES, flush_model) == 3);
   check_zero(block);

   /* Random writes, several per page: the count is the number of distinct pages. */
   for (int round = 0; round < 2000; round++) {
      uint8_t touched[RADV_PS5_PRT_ZERO_BYTES / RADV_PS5_PRT_ZERO_PAGE] = {0};
      uint64_t distinct = 0;
      const unsigned writes = (unsigned)(rng() % 40);
      for (unsigned i = 0; i < writes; i++) {
         const uint64_t at = rng() % RADV_PS5_PRT_ZERO_BYTES;
         block[at] = (uint8_t)(1 + rng() % 255);
         if (!touched[at / RADV_PS5_PRT_ZERO_PAGE]) {
            touched[at / RADV_PS5_PRT_ZERO_PAGE] = 1;
            distinct++;
         }
      }
      assert(radv_ps5_prt_zero_scrub(block, RADV_PS5_PRT_ZERO_BYTES, flush_model) == distinct);
      assert(distinct <= pages);
      check_zero(block);
   }

   /* Due-check: the first call passes, a call inside the interval does not, one after it does; the interval counts from the last pass. */
   atomic_uint_fast64_t last = 0;
   assert(radv_ps5_prt_zero_scrub_due(5, &last, 100));
   assert(!radv_ps5_prt_zero_scrub_due(50, &last, 100));
   assert(!radv_ps5_prt_zero_scrub_due(104, &last, 100));
   assert(radv_ps5_prt_zero_scrub_due(105, &last, 100));
   assert(!radv_ps5_prt_zero_scrub_due(204, &last, 100));
   assert(radv_ps5_prt_zero_scrub_due(205, &last, 100));

   /* Racing callers at the same instant: exactly one wins. */
   for (int round = 0; round < 200; round++) {
      pthread_t threads[8];
      atomic_store(&race_last, 0);
      atomic_store(&race_winners, 0);
      for (int i = 0; i < 8; i++)
         pthread_create(&threads[i], NULL, racer, NULL);
      for (int i = 0; i < 8; i++)
         pthread_join(threads[i], NULL);
      assert(atomic_load(&race_winners) == 1);
   }

   free(block);
   puts("radv-prt-zero: ok");
   return 0;
}
