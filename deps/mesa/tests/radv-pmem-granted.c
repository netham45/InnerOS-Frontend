/* LD_PRELOAD shims for radv-pmem-counters, standing in for what the GPU server exports to the RADV DSO:
 *  - ps5wl_gpu_budget_reserve/_release (always built: RADV fails closed without them), counting the live reserved bytes;
 *  - with -DWITH_GRANTED, ps5wl_venus_gpu_granted: answers 1 when PS5WL_TEST_GRANTED=1, else 0 (the Venus pool says whether a range lies in
 *    a chunk that was granted GPU read/write when it was mapped). */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

static int64_t live;
int ps5wl_gpu_budget_reserve(unsigned kind, uint64_t bytes)
{
   (void)kind;
   __atomic_fetch_add(&live, (int64_t)bytes, __ATOMIC_RELAXED);
   return 0;
}
void ps5wl_gpu_budget_release(unsigned kind, uint64_t bytes)
{
   (void)kind;
   __atomic_fetch_sub(&live, (int64_t)bytes, __ATOMIC_RELAXED);
}
int64_t ps5wl_test_budget_live(void) { return __atomic_load_n(&live, __ATOMIC_RELAXED); }

#ifdef WITH_GRANTED
static unsigned calls;
int ps5wl_venus_gpu_granted(const void *pointer, size_t bytes)
{
   (void)pointer; (void)bytes;
   calls++;
   const char *e = getenv("PS5WL_TEST_GRANTED");
   return e && *e == '1';
}
unsigned ps5wl_test_granted_calls(void) { return calls; }
#endif
