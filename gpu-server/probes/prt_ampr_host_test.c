/* SPDX-License-Identifier: MIT
 * Host-only fake retail AMPR exports for radv_ps5_prt.c. No GPU commands run. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "radv_ps5_platform.h"

#define START UINT64_C(0x4000000000)
#define END (START + UINT64_C(0x800000))
#define PAGE UINT64_C(0x4000)
#define STAGING (END - UINT64_C(0x200000))

struct command { uint32_t type, offset, count, bytes; void *base; };
struct result { int32_t result; uint32_t error_offset; };
static uint32_t id, waits, maps, prt_maps, remaps, unmaps, releases;
static uint64_t expected_va, expected_direct;
static bool fail_wait;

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
   assert(bytes == PAGE || bytes == UINT64_C(0x200000));
   assert(va == STAGING || va == expected_va);
   ++prt_maps; cb->offset += 16; ++cb->count;
   return 0;
}
static int64_t map_direct(struct command *cb, uint64_t va, uint64_t physical,
                          uint64_t bytes, int type, int access)
{
   assert(va == STAGING && physical == expected_direct && bytes == PAGE);
   assert(type == 12 && access == 0x33);
   ++maps; cb->offset += 28; ++cb->count;
   return 0;
}
static int64_t remap_into_prt(struct command *cb, uint64_t va, uint64_t source,
                               uint64_t bytes, int access, uint32_t opcode)
{
   assert(va == expected_va && source == STAGING && bytes == PAGE);
   assert(access == 0x33 && opcode == 0);
   ++remaps; cb->offset += 28; ++cb->count;
   return 0;
}
static int64_t unmap_to_prt(struct command *cb, uint64_t va, uint64_t bytes)
{
   assert(va == expected_va && bytes == PAGE);
   ++unmaps; cb->offset += 16; ++cb->count;
   return 0;
}
static int64_t unmap(struct command *cb, uint64_t va, uint64_t bytes)
{
   assert((va == STAGING && bytes == PAGE) ||
          (va == expected_va && bytes == UINT64_C(0x200000)));
   ++releases; cb->offset += 16; ++cb->count;
   return 0;
}
static int64_t submit(void *buffer, uint32_t offset_bytes, uint32_t priority,
                      struct result *res, uint32_t *submit_id)
{
   assert(buffer && offset_bytes && offset_bytes <= 4096 && priority == 1);
   *submit_id = ++id;
   res->result = 0;
   return 0;
}
static int64_t wait_completion(uint32_t submit_id)
{
   assert(submit_id == id);
   ++waits;
   if (fail_wait) { fail_wait = false; return 0x80020016; }
   return 0;
}
static void ranges(uint64_t *start, uint64_t *end, uint64_t *multi_start, uint64_t *multi_end)
{
   *start = START; *end = END;
   *multi_start = END + UINT64_C(0x200000);
   *multi_end = *multi_start + UINT64_C(0x200000);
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
   SYMBOL("AmmCommandBufferRemapIntoPrt", remap_into_prt);
   SYMBOL("AmmCommandBufferUnmapToPrt", unmap_to_prt);
   SYMBOL("AmmCommandBufferUnmap", unmap);
   SYMBOL("AmmSubmitCommandBuffer2", submit);
   SYMBOL("AmmWaitCommandBufferCompletion", wait_completion);
   SYMBOL("AmmGetVirtualAddressRanges", ranges);
#undef SYMBOL
   fprintf(stderr, "unexpected AMPR symbol %s\n", symbol);
   return NULL;
}

int main(void)
{
   uint64_t start = 0, end = 0;
   expected_va = START;
   expected_direct = UINT64_C(0x100000) + PAGE;
   assert(ps5_prt_range(&start, &end));
   assert(start == START && end == STAGING);
   assert(prt_maps == 1 && releases == 1 && waits == 2); /* 16 KiB self-test */
   assert(!ps5_prt_into((void *)(uintptr_t)(end - PAGE), 2 * PAGE));
   assert(!ps5_prt_into((void *)(uintptr_t)start, PAGE - 1));
   assert(ps5_prt_into((void *)(uintptr_t)start, UINT64_C(0x200000)));
   struct radv_ps5_memory bo = {.physical = UINT64_C(0x100000), .bytes = 4 * PAGE};
   assert(ps5_prt_map((void *)(uintptr_t)start, PAGE, &bo, PAGE));
   assert(maps == 1 && remaps == 1);
   assert(ps5_prt_unmap_to_prt((void *)(uintptr_t)start, PAGE));
   assert(ps5_prt_release((void *)(uintptr_t)start, UINT64_C(0x200000)));
   assert(ps5_prt_wait());
   fail_wait = true;
   assert(!ps5_prt_into((void *)(uintptr_t)start, PAGE));
   assert(!ps5_prt_range(&start, &end)); /* no success after hardware failure */
   puts("AMPR marshaling, alignment, completion, and failure latch PASS");
   return 0;
}
