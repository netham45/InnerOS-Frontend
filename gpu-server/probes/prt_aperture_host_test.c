/* SPDX-License-Identifier: MIT
 * Host-only model of the kernel PRT aperture; no GPU commands are submitted. */
#include <assert.h>
#include <stdbool.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "radv_ps5_platform.h"

#define START UINT64_C(0x1000000000)
#define APERTURE_BYTES UINT64_C(0x3000000000)
#define MIN_BYTES UINT64_C(0x400000000)
#define PAGE UINT64_C(0x4000)
#define BLOCK UINT64_C(0x10000)
static bool reserved, aperture, mapped;
static unsigned reservations, aperture_calls, binds, unbinds;
static bool fail_set, fail_reserve, fragmented;
static unsigned stats_lines, failure_lines, recent_lines, stall_lines;
static char first_stats[320], last_failure[320], last_recent[384], stall_stats[384];

static void mock_ps5log(const char *format, ...)
{
   char line[384];
   va_list args;
   va_start(args, format);
   vsnprintf(line, sizeof(line), format, args);
   va_end(args);
   if (strstr(line, "PRT aperture stats ")) {
      if (!stats_lines)
         snprintf(first_stats, sizeof(first_stats), "%s", line);
      stats_lines++;
   } else if (strstr(line, "PRT aperture bind range failed va=")) {
      snprintf(last_failure, sizeof(last_failure), "%s", line);
      failure_lines++;
   } else if (strstr(line, "PRT aperture stall recent ")) {
      snprintf(last_recent, sizeof(last_recent), "%s", line);
      recent_lines++;
   } else if (strstr(line, "PRT aperture stall stats ")) {
      snprintf(stall_stats, sizeof(stall_stats), "%s", line);
      stall_lines++;
   }
}

int32_t sceKernelSetPrtAperture(uint32_t index, uint64_t start, uint64_t bytes);
void *mock_dlsym(void *module, const char *symbol)
{
   (void)module;
   if (!strcmp(symbol, "ps5log"))
      return (void *)mock_ps5log;
   if (!strcmp(symbol, "sceKernelSetPrtAperture"))
      return (void *)sceKernelSetPrtAperture;
   assert(!"unexpected kernel symbol");
   return NULL;
}

int32_t sceKernelReserveVirtualRange(void **address, size_t bytes, int flags, size_t alignment)
{
   assert((uintptr_t)*address >= START && alignment == PAGE && flags == 0x80);
   assert(bytes == BLOCK || (bytes >= MIN_BYTES && bytes <= APERTURE_BYTES));
   ++reservations;
   if ((fail_reserve && bytes != BLOCK) || (fragmented && bytes == APERTURE_BYTES))
      return -2;
   reserved = true;
   return 0;
}

int32_t sceKernelSetPrtAperture(uint32_t index, uint64_t start, uint64_t bytes)
{
   assert(reserved && index == 0 && start == START &&
          bytes == APERTURE_BYTES / (fragmented ? 2 : 1));
   assert(!aperture_calls++);
   if (fail_set)
      return -3;
   aperture = true;
   return 0;
}

int32_t sceKernelMapDirectMemory(void **address, size_t bytes, int protection, int flags,
                                 int64_t physical, size_t alignment)
{
   assert(aperture && reserved && !mapped && *address == (void *)(uintptr_t)START);
   assert(bytes == BLOCK && alignment == PAGE && protection == 0xf3 && flags == 0x10);
   assert(physical == INT64_C(0x104000));
   reserved = false;
   mapped = true;
   ++binds;
   return 0;
}

int32_t sceKernelMunmap(void *address, size_t bytes)
{
   assert(address == (void *)(uintptr_t)START);
   assert((bytes == BLOCK && (mapped || reserved)) || (bytes == APERTURE_BYTES && reserved));
   mapped = reserved = false;
   ++unbinds;
   return 0;
}

int main(int argc, char **argv)
{
   if (argc > 1)
      fail_set = !strcmp(argv[1], "set-failure");
   if (argc > 1)
      fail_reserve = !strcmp(argv[1], "reserve-failure");
   if (argc > 1)
      fragmented = !strcmp(argv[1], "fragmented");
   uint64_t start = 0, end = 0;
   assert(ps5_prt_available() && ps5_prt_available());
   assert(!reservations && !aperture_calls && !binds && !unbinds);
   if (fail_reserve || fail_set) {
      assert(!ps5_prt_range(&start, &end));
      assert(!ps5_prt_range(&start, &end));
      assert(reservations >= 1 && aperture_calls == (unsigned)fail_set);
      puts("PRT aperture failure latches PASS");
      return 0;
   }
   assert(ps5_prt_range(&start, &end));
   assert(start == START && end == START + APERTURE_BYTES / (fragmented ? 2 : 1));
   assert(reservations == (fragmented ? 2u : 1u) && aperture_calls == 1 && reserved && aperture);
   struct radv_ps5_memory bo = {.physical = INT64_C(0x100000), .bytes = BLOCK + PAGE};
   ps5_prt_sparse_created(BLOCK);
   assert(ps5_prt_map((void *)(uintptr_t)start, BLOCK, &bo, PAGE));
   assert(binds == 1 && mapped);
   assert(stats_lines == 1);
   assert(strstr(first_stats, "bind=1/1/0 unbind=0/0/0"));
   assert(strstr(first_stats, "sparse_create=1 sparse_destroy=0 sparse_va=65536 bound_bytes=65536"));
   assert(ps5_prt_unmap_to_prt((void *)(uintptr_t)start, BLOCK));
   assert(unbinds == 1 && reservations == (fragmented ? 3u : 2u) && reserved && !mapped && aperture);
   assert(ps5_prt_map((void *)(uintptr_t)start, BLOCK, &bo, PAGE));
   assert(binds == 2 && mapped);
   assert(ps5_prt_release((void *)(uintptr_t)start, BLOCK));
   assert(unbinds == 2 && reservations == (fragmented ? 4u : 3u) && reserved && !mapped);
   ps5_prt_sparse_destroyed(BLOCK);
   assert(!ps5_prt_map((void *)(uintptr_t)start, BLOCK, &bo, 1));
   assert(failure_lines == 1);
   assert(strstr(last_failure, "va=0x0000001000000000 len=0x10000"));
   assert(strstr(last_failure, "physical=0x0000000000100001 prot=0xf3 rc=0xffffffff"));
   ps5_prt_dump_recent();
   assert(stall_lines == 1 && recent_lines == 5);
   assert(strstr(stall_stats, "bind=3/2/1 unbind=2/2/0"));
   assert(strstr(stall_stats, "sparse_va=0 bound_bytes=0"));
   assert(strstr(last_recent, "op=bind va=0x0000001000000000 len=0x10000"));
   puts("PRT aperture lazy init, bind, unbind, rebind and release PASS");
   return 0;
}
