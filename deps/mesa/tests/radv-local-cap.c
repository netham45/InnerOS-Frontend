/* Host check of Mesa 0143: cc -std=gnu11 -Wall -Wextra -Werror -I<tree>/src/amd/vulkan/winsys/ps5 -I<tree>/src/amd/vulkan -I<tree>/src -I<tree>/include radv-local-cap.c  (a tree patched through 0143). */
#include <assert.h>
#include <stdio.h>
#include "radv_ps5_heap_budget.h"
#define MIB (UINT64_C(1) << 20)
int main(void) {
   assert(radv_ps5_local_cap_bytes(NULL) == 0 && radv_ps5_local_cap_bytes("") == 0 && radv_ps5_local_cap_bytes("0") == 0);
   assert(radv_ps5_local_cap_bytes("4608") == 4608 * MIB && radv_ps5_local_cap_bytes("4608x") == 0 && radv_ps5_local_cap_bytes("-1") == 0);
   const struct radv_ps5_heap_bytes split = {.local = 2560 * MIB, .gtt = 3520 * MIB};
   struct radv_ps5_heap_bytes s = radv_ps5_heap_sizes_balloon_capped(split, 3686 * MIB, 0);
   assert(s.local == 2560 * MIB + 3686 * MIB && s.gtt == 3520 * MIB + 3686 * MIB);         /* no cap: as 0139 */
   s = radv_ps5_heap_sizes_balloon_capped(split, 3686 * MIB, 4608 * MIB);
   assert(s.local == 4608 * MIB && s.gtt == 3520 * MIB + 3686 * MIB);                       /* DEVICE_LOCAL reported at the cap, the GTT-like heap untouched */
   s = radv_ps5_heap_sizes_balloon_capped((struct radv_ps5_heap_bytes){.local = 3000 * MIB}, 3686 * MIB, 4608 * MIB);
   assert(s.local == 4608 * MIB && s.gtt == 0);                                             /* unified: the only heap */
   s = radv_ps5_heap_sizes_balloon_capped(split, 1000 * MIB, 8192 * MIB);
   assert(s.local == 3560 * MIB);                                                           /* a cap above the heap changes nothing */
   s = radv_ps5_heap_sizes_balloon_capped(split, 3686 * MIB, 1);
   assert(s.local == RADV_PS5_PAGE_BYTES);                                                  /* never zero */
   const struct radv_ps5_heap_bytes b = radv_ps5_heap_budgets(radv_ps5_heap_sizes_balloon_capped(split, 3686 * MIB, 4608 * MIB), (struct radv_ps5_heap_bytes){.local = 1000 * MIB, .gtt = 200 * MIB}, 600 * MIB, 3686 * MIB);
   assert(b.local <= 4608 * MIB);                                                           /* the budget never exceeds the reported size */
   puts("radv-local-cap: ok");
   return 0;
}
