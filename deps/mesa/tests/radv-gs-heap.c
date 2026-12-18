/* SPDX-License-Identifier: MIT */
/* Host test of the sizing of the heaps of geometry shaders run as compute (winsys/ps5/radv_ps5_gs_heap.h): 64 MiB until a recording is measured, then twice the
 * peak use (4 MiB at least), doubled by an overflow up to 64 MiB, a heap replaced only when it is the wrong size.
 *   cc -std=gnu11 -Wall -Wextra -Werror -I src/amd/vulkan/winsys/ps5 -o radv-gs-heap deps/mesa/tests/radv-gs-heap.c && ./radv-gs-heap */
#include <assert.h>
#include <stdio.h>

#include "radv_ps5_gs_heap.h"

#define MIB (UINT64_C(1) << 20)
#define OVERHEAD (256u + (64u << 10)) /* RADV_GS_COMPUTE_HEAP_HEADER + RADV_GS_COMPUTE_HEAP_GUARD */

/* The size field the GPU's heap header carries for a BO of this size. */
static uint32_t
usable(uint64_t bo)
{
   return (uint32_t)(bo - OVERHEAD);
}

int
main(void)
{
   struct radv_ps5_gs_heap_stats s = {0};

   /* Nothing measured: the maximum, and the heaps are counted. */
   assert(radv_ps5_gs_heap_bytes(&s) == 64 * MIB && s.heaps == 1);
   /* A heap whose recording never ran (size 0 in the header) teaches nothing. */
   assert(!radv_ps5_gs_heap_observe(&s, 0, 0, 64 * MIB, OVERHEAD) && s.target == 0 && s.peak == 0);
   /* A recording that used nothing (the draws all drew nothing) neither. */
   assert(!radv_ps5_gs_heap_observe(&s, 0, usable(64 * MIB), 64 * MIB, OVERHEAD) && s.peak == 0);

   /* 1 MiB used of a 64 MiB heap: the target is 4 MiB (2 x 1 MiB + overhead rounds to 3 MiB, the minimum is 4) and the big heap is replaced. */
   assert(radv_ps5_gs_heap_observe(&s, 1 * MIB, usable(64 * MIB), 64 * MIB, OVERHEAD));
   assert(s.peak == 1 * MIB && s.target == 4 * MIB && s.overflows == 0);
   assert(radv_ps5_gs_heap_bytes(&s) == 4 * MIB);
   /* The same use of the 4 MiB heap, or of a heap less than twice the target, keeps it. */
   assert(!radv_ps5_gs_heap_observe(&s, 1 * MIB, usable(4 * MIB), 4 * MIB, OVERHEAD));
   assert(!radv_ps5_gs_heap_observe(&s, 1 * MIB, usable(7 * MIB), 7 * MIB, OVERHEAD));
   assert(radv_ps5_gs_heap_observe(&s, 1 * MIB, usable(8 * MIB), 8 * MIB, OVERHEAD));   /* twice the target: replaced */

   /* The peak only goes up: 20 MiB used makes the target 41 MiB (2 x 20 MiB + overhead, rounded up), and a later small use does not lower it. */
   assert(!radv_ps5_gs_heap_observe(&s, 20 * MIB, usable(64 * MIB), 64 * MIB, OVERHEAD));   /* 41 MiB x 2 > 64: kept */
   assert(s.peak == 20 * MIB && s.target == 41 * MIB);
   assert(!radv_ps5_gs_heap_observe(&s, 2 * MIB, usable(41 * MIB), 41 * MIB, OVERHEAD));
   assert(s.peak == 20 * MIB && s.target == 41 * MIB);
   /* A use that would want more than 64 MiB is capped there. */
   assert(!radv_ps5_gs_heap_observe(&s, 40 * MIB, usable(64 * MIB), 64 * MIB, OVERHEAD));
   assert(s.target == 64 * MIB && radv_ps5_gs_heap_bytes(&s) == 64 * MIB);

   /* An overflow doubles what the heap had, for the device, and replaces it: a fresh device that learned a small peak. */
   struct radv_ps5_gs_heap_stats d = {0};
   assert(radv_ps5_gs_heap_observe(&d, 1 * MIB, usable(64 * MIB), 64 * MIB, OVERHEAD) && d.target == 4 * MIB);
   assert(radv_ps5_gs_heap_observe(&d, usable(4 * MIB) + 16, usable(4 * MIB), 4 * MIB, OVERHEAD));   /* bottom past size */
   assert(d.overflows == 1 && d.floor == 8 * MIB && d.target == 8 * MIB);
   assert(radv_ps5_gs_heap_bytes(&d) == 8 * MIB);
   assert(radv_ps5_gs_heap_observe(&d, usable(8 * MIB) + 16, usable(8 * MIB), 8 * MIB, OVERHEAD));
   assert(d.floor == 16 * MIB && d.target == 16 * MIB);
   /* The floor holds against a smaller peak measured afterwards (the heap at the floor is not shrunk below it). */
   assert(!radv_ps5_gs_heap_observe(&d, 1 * MIB, usable(16 * MIB), 16 * MIB, OVERHEAD));
   assert(d.target == 16 * MIB && d.floor == 16 * MIB);
   assert(radv_ps5_gs_heap_observe(&d, 1 * MIB, usable(64 * MIB), 64 * MIB, OVERHEAD));   /* but a 64 MiB heap is 4 x the target: replaced */
   /* Doubling stops at 64 MiB: an overflow of the largest heap changes nothing and does not ask for a bigger one. */
   assert(radv_ps5_gs_heap_observe(&d, usable(16 * MIB) + 16, usable(16 * MIB), 16 * MIB, OVERHEAD) && d.floor == 32 * MIB);
   assert(radv_ps5_gs_heap_observe(&d, usable(32 * MIB) + 16, usable(32 * MIB), 32 * MIB, OVERHEAD) && d.floor == 64 * MIB);
   assert(!radv_ps5_gs_heap_observe(&d, usable(64 * MIB) + 16, usable(64 * MIB), 64 * MIB, OVERHEAD));
   assert(d.floor == 64 * MIB && d.target == 64 * MIB && d.overflows == 5);
   /* An overflow before any peak is known goes straight to the maximum. */
   struct radv_ps5_gs_heap_stats e = {0};
   assert(radv_ps5_gs_heap_observe(&e, usable(8 * MIB) + 16, usable(8 * MIB), 8 * MIB, OVERHEAD) && e.target == 64 * MIB);
   /* Rounding: 2 x 3 MiB + overhead is 7 MiB. */
   struct radv_ps5_gs_heap_stats r = {0};
   radv_ps5_gs_heap_observe(&r, 3 * MIB, usable(64 * MIB), 64 * MIB, OVERHEAD);
   assert(r.target == 7 * MIB);
   puts("PS5 RADV GS-as-compute heap sizing passed");
   return 0;
}
