/* SPDX-License-Identifier: MIT
 * Host-only fake retail AMPR exports for radv_ps5_prt.c. No GPU commands run. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "radv_ps5_platform.h"

#define START UINT64_C(0x80000000000)
#define END (START + UINT64_C(0x2000000))
#define PAGE UINT64_C(0x4000)
#define CHUNK UINT64_C(0x200000)
#define DONATION UINT64_C(0x4000000)
static _Alignas(2097152) unsigned char direct_command_page[CHUNK];
static unsigned command_allocations, command_maps, scratch_allocations, scratch_releases;

struct command { uint32_t type, offset, count, bytes; void *base; };
struct result { int32_t result; uint32_t error_offset; };
static uint32_t id, waited_id, waits, maps, prt_maps, unmaps, releases, range_calls, donations;
static unsigned selftest_step, timeout_step;
static uint64_t expected_va, expected_direct;
static bool fail_wait, inject_rc4, injected_rc4;

void *mock_dlopen(const char *name, int flags)
{
   (void)flags;
   assert(strcmp(name, "libSceAmpr.sprx") == 0);
   return (void *)1;
}

char *mock_dlerror(void) { return "fake module error"; }
static void construct(void *obj) { (void)obj; }
static void destroy(void *obj) { (void)obj; }
static int64_t set_buffer(struct command *cb, void *memory, uint32_t size)
{
   assert(((uintptr_t)memory & 63) == 0 && size == 4096);
   assert(!cb->base && !cb->offset && !cb->count);
   cb->base = memory;
   cb->bytes = size;
   return 0;
}
static void *base(const struct command *cb) { return cb->base; }
static uint32_t offset(const struct command *cb) { return cb->offset; }
static int64_t map_as_prt(struct command *cb, uint64_t va, uint64_t bytes)
{
   assert(selftest_step == 4 && scratch_releases == 1);
   assert(bytes == CHUNK);
   assert(va == expected_va + (unmaps < 2 ? unmaps * CHUNK : 0));
   ++prt_maps; cb->offset += 16; ++cb->count;
   return 0;
}
static int64_t map_direct(struct command *cb, uint64_t va, uint64_t physical,
                          uint64_t bytes, int type, int access)
{
   assert(va == expected_va);
   if (bytes == CHUNK) {
      assert(physical == UINT64_C(0x40200000) && type == 12 && access == 0x33);
      assert(selftest_step == 0 || selftest_step == 2);
      ++selftest_step;
   } else {
      assert(selftest_step == 4 && physical == expected_direct && bytes == PAGE);
      assert(type == 12 && access == 0x33);
      ++maps;
   }
   cb->offset += 28; ++cb->count;
   return 0;
}
static int64_t unmap_to_prt(struct command *cb, uint64_t va, uint64_t bytes)
{
   if (selftest_step == 3) {
      assert(va == expected_va && bytes == CHUNK);
      ++selftest_step;
   } else {
      assert(selftest_step == 4);
      assert(va == expected_va + (unmaps < 2 ? unmaps * CHUNK : 0));
      assert(bytes == (unmaps < 2 ? CHUNK : PAGE));
      ++unmaps;
   }
   cb->offset += 16; ++cb->count;
   return 0;
}
static int64_t unmap(struct command *cb, uint64_t va, uint64_t bytes)
{
   assert(va == expected_va);
   if (selftest_step == 1) {
      assert(bytes == CHUNK);
      ++selftest_step;
   } else {
      assert(selftest_step == 4 && bytes == 2 * CHUNK);
      ++releases;
   }
   cb->offset += 16; ++cb->count;
   return 0;
}
static int64_t submit(void *buffer, uint32_t offset_bytes, uint32_t priority,
                      struct result *res, uint32_t *submit_id)
{
   assert(buffer == direct_command_page && offset_bytes && offset_bytes <= 4096 && priority == 1);
   *submit_id = ++id;
   res->result = inject_rc4 && prt_maps == 1 && !injected_rc4
                 ? (int32_t)0x80020004u : 0;
   if (res->result)
      injected_rc4 = true;
   return 0;
}
static int64_t wait_completion(uint32_t submit_id)
{
   assert(submit_id == id && submit_id != waited_id);
   waited_id = submit_id;
   ++waits;
   if (timeout_step == submit_id) { sleep(6); return 0; }
   if (fail_wait) { fail_wait = false; return 0x80020016; }
   return 0;
}
int32_t sceKernelAllocateDirectMemory(int64_t start, int64_t end, size_t bytes,
                                      size_t alignment, int type, int64_t *physical)
{
   assert(start == 0 && end == (INT64_C(12) << 30));
   assert(bytes == CHUNK && alignment == CHUNK && type == 12);
   if (scratch_allocations++ == 0) {
      assert(!command_allocations && !id);
      *physical = INT64_C(0x40200000);
   } else {
      assert(scratch_allocations == 2 && command_allocations++ == 0);
      *physical = INT64_C(0x40000000);
   }
   return 0;
}
int32_t sceKernelMapDirectMemory(void **address, size_t bytes, int protection, int flags,
                                 int64_t physical, size_t alignment)
{
   assert(bytes == CHUNK && alignment == CHUNK && protection == 0x13 && !flags);
   assert(physical == INT64_C(0x40000000) && command_maps++ == 0);
   *address = direct_command_page;
   return 0;
}
int32_t sceKernelReleaseDirectMemory(int64_t physical, size_t bytes)
{
   assert(physical == INT64_C(0x40200000) && bytes == CHUNK);
   assert(selftest_step == 4 && waited_id == 4 && !timeout_step);
   ++scratch_releases;
   return 0;
}
int32_t sceKernelMunmap(void *address, size_t bytes)
{
   (void)address; (void)bytes;
   assert(!"live AMPR command memory must not be unmapped");
   return -1;
}
int64_t sceKernelGetDirectMemorySize(void) { return INT64_C(12) << 30; }
static int64_t give_direct(uint64_t start, uint64_t end, uint64_t bytes, uint64_t alignment,
                           uint32_t usage, int64_t *physical)
{
   assert(start == 0 && end == (UINT64_C(12) << 30));
   assert(bytes == DONATION && alignment == CHUNK && usage == 1 && physical);
   *physical = (int64_t)(UINT64_C(0x20000000) + donations * DONATION);
   ++donations;
   return 0;
}
static void ranges(uint64_t *start, uint64_t *end, uint64_t *multi_start, uint64_t *multi_end)
{
   ++range_calls;
   *start = START; *end = END;
   *multi_start = END + CHUNK;
   *multi_end = *multi_start + CHUNK;
}

void *mock_dlsym(void *module, const char *symbol)
{
   if (!strcmp(symbol, "ps5log")) return NULL;
   assert(module == (void *)1);
#define SYMBOL(name, function) if (!strcmp(symbol, "sceAmpr" name)) return (void *)function
   SYMBOL("AmmCommandBufferConstructor", construct);
   SYMBOL("AmmCommandBufferDestructor", destroy);
   SYMBOL("CommandBufferSetBuffer", set_buffer);
   SYMBOL("CommandBufferGetBufferBaseAddress", base);
   SYMBOL("CommandBufferGetCurrentOffset", offset);
   SYMBOL("AmmCommandBufferMapAsPrt", map_as_prt);
   SYMBOL("AmmCommandBufferMapDirect", map_direct);
   SYMBOL("AmmCommandBufferUnmapToPrt", unmap_to_prt);
   SYMBOL("AmmGiveDirectMemory", give_direct);
   SYMBOL("AmmCommandBufferUnmap", unmap);
   SYMBOL("AmmSubmitCommandBuffer2", submit);
   SYMBOL("AmmWaitCommandBufferCompletion", wait_completion);
   SYMBOL("AmmGetVirtualAddressRanges", ranges);
#undef SYMBOL
   fprintf(stderr, "unexpected AMPR symbol %s\n", symbol);
   return NULL;
}

int main(int argc, char **argv)
{
   inject_rc4 = argc > 1 && !strcmp(argv[1], "retry");
   uint64_t start = 0, end = 0;
   expected_va = START;
   expected_direct = UINT64_C(0x100000) + PAGE;
   assert(ps5_prt_available());
   assert(ps5_prt_available());
   assert(!range_calls && !waits && !prt_maps && !releases && !donations);
   if (argc > 1 && !strncmp(argv[1], "timeout", 7)) {
      timeout_step = !strcmp(argv[1], "timeout-unmap") ? 2 :
                     !strcmp(argv[1], "timeout-map2") ? 3 :
                     !strcmp(argv[1], "timeout-entry") ? 4 : 1;
      assert(!ps5_prt_range(&start, &end));
      assert(waits == timeout_step && id == timeout_step);
      assert(selftest_step == timeout_step && !prt_maps && !donations);
      assert(!scratch_releases && command_allocations == 1 && command_maps == 1);
      unsigned char snapshot[PAGE];
      memcpy(snapshot, direct_command_page, sizeof(snapshot));
      assert(!ps5_prt_into((void *)(uintptr_t)START, CHUNK));
      assert(!ps5_prt_wait());
      assert(!ps5_prt_range(&start, &end));
      assert(id == timeout_step && !memcmp(snapshot, direct_command_page, sizeof(snapshot)));
      puts("AMPR selftest stops on timeout without releasing scratch PASS");
      return 0;
   }
   assert(ps5_prt_range(&start, &end));
   assert(start == START && end == END);
   assert(range_calls == 1 && selftest_step == 4 && scratch_releases == 1);
   assert(id == 4 && waits == 4 && !prt_maps && !releases && !donations);
   assert(command_allocations == 1 && command_maps == 1);
   assert(!ps5_prt_into((void *)(uintptr_t)(end - PAGE), 2 * PAGE));
   assert(!ps5_prt_into((void *)(uintptr_t)start, PAGE - 1));
   assert(ps5_prt_into((void *)(uintptr_t)start, 2 * CHUNK));
   assert(command_allocations == 1 && command_maps == 1);
   assert(prt_maps == 2 + (unsigned)inject_rc4 && unmaps == 2);
   assert(donations == 1 + (unsigned)inject_rc4);
   struct radv_ps5_memory bo = {.physical = UINT64_C(0x100000), .bytes = 4 * PAGE};
   assert(ps5_prt_map((void *)(uintptr_t)start, PAGE, &bo, PAGE));
   assert(maps == 1 && unmaps == 2 && releases == 0);
   assert(ps5_prt_unmap_to_prt((void *)(uintptr_t)start, PAGE));
   assert(ps5_prt_map((void *)(uintptr_t)start, PAGE, &bo, PAGE));
   assert(maps == 2 && unmaps == 3 && releases == 0);
   assert(ps5_prt_unmap_to_prt((void *)(uintptr_t)start, PAGE));
   assert(ps5_prt_release((void *)(uintptr_t)start, 2 * CHUNK));
   assert(unmaps == 4 && releases == 1 && ps5_prt_wait());
   fail_wait = true;
   assert(!ps5_prt_into((void *)(uintptr_t)start, CHUNK));
   assert(!ps5_prt_range(&start, &end)); /* no success after hardware failure */
   puts("AMPR lazy donation, chunked PRT, direct bind, unbind, retry and failure latch PASS");
   return 0;
}
