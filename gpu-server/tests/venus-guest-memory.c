/* Venus memory over guest pages on a real native Vulkan driver (lavapipe): a file stands for guest RAM and gpud's mapping backend maps it; a vkr resource over two
 * scattered runs (vkr_context_create_guest_resource) is imported by the guest's vkAllocateMemory (VkImportMemoryResourceInfoMESA, the Venus driver's own encoders,
 * tests/venus-wire.c); the GPU fills a buffer bound to it and the bytes must be in the guest's pages, in run order.  The pages stay mapped while the memory lives after
 * the resource is gone and are unmapped once both are gone.  Exits 77 when the loader or the ICD cannot be used.
 *   VK_ICD_FILENAMES=.../lvp_icd.json venus-guest-memory-test */
#define _GNU_SOURCE
#include "venus-wire.h"
#include "gpud_guest.h"
#include "ps5wl_gpud.h"
#include "vkr_context.h"

#include <assert.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* bytes the process heap holds: its arena blocks and its blocks of their own mapping (large ones) */
static size_t heap_bytes(void)
{
    const struct mallinfo2 m = mallinfo2();
    return m.uordblks + m.hblkhd;
}

#define MIB (UINT64_C(1) << 20)
static int guest_fd;

static int test_reserve(void *opaque, uint64_t bytes, uint64_t alignment, void **va)
{
    (void)opaque;
    uint8_t *raw = mmap(NULL, bytes + alignment, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) return -ENOMEM;
    uint8_t *base = (uint8_t *)(((uintptr_t)raw + alignment - 1) & ~(uintptr_t)(alignment - 1));
    if (base > raw) munmap(raw, (size_t)(base - raw));
    munmap(base + bytes, (size_t)(raw + alignment - base));
    *va = base;
    return 0;
}

static int test_map(void *opaque, void *va, uint64_t offset, uint64_t bytes)
{
    (void)opaque;
    return mmap(va, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, guest_fd, (off_t)offset) == va ? 0 : -ENOMEM;
}

static int test_unmap(void *opaque, void *va, uint64_t bytes, bool keep)
{
    (void)opaque;
    if (!keep) return munmap(va, bytes) ? -EIO : 0;
    return mmap(va, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == va ? 0 : -EIO;
}

static void retire(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id) { (void)ctx_id; (void)ring_idx; (void)fence_id; }

static bool submit(struct vkr_context *ctx, struct wire *w)
{
    const bool ok = vkr_context_submit_cmd(ctx, w->p, w->n);
    wire_reset(w);
    return ok && !vkr_context_get_fatal(ctx);
}

static uint32_t guest_word(uint64_t addr)
{
    uint32_t value = 0;
    assert(pread(guest_fd, &value, sizeof(value), (off_t)addr) == sizeof(value));
    return value;
}

/* what the guest is told about memory, read through a reply stream in guest pages as its driver does */
static unsigned query_heaps(struct vkr_context *ctx, struct wire *w, const struct wire_ids *ids, struct wire_heap heaps[16])
{
    const struct gpud_guest_run run = {64 * MIB, 64 * 1024};
    const uint32_t res = 0x80000002u;
    struct gpud_guest_map *map;
    assert(gpud_guest_map_create(&run, 1, true, &map) == 0);
    assert(vkr_context_create_guest_resource(ctx, res, run.length, map));
    assert(gpud_guest_map_drop(map) == 0);
    wire_memory_query(w, ids, res, run.length);
    assert(submit(ctx, w));
    static uint8_t reply[64 * 1024];
    assert(pread(guest_fd, reply, sizeof(reply), (off_t)run.addr) == (ssize_t)sizeof(reply));
    vkr_context_destroy_resource(ctx, res);
    return wire_memory_reply(reply, sizeof(reply), heaps);
}

static int test_room(void *opaque, uint64_t bytes)
{
    (void)opaque;
    (void)bytes;
    return 1;
}

int main(void)
{
    char path[] = "venus-guest-memXXXXXX";
    guest_fd = mkstemp(path);
    assert(guest_fd >= 0 && !ftruncate(guest_fd, (off_t)(512 * MIB)));
    unlink(path);
    static const struct ps5wl_gpud_guest_ops ops = {.reserve = test_reserve, .map = test_map, .unmap = test_unmap, .room = test_room};
    assert(ps5wl_gpud_guest_enable(&ops, NULL) == 0);
    /* before the guest set its limits a device keeps the driver's allocator: with no pool chunk yet, a 256 KiB shader module comes from the heap */
    {
        struct vkr_context *early = vkr_context_create(299, retire, 5, "early");
        if (!early) {
            puts("venus-guest-memory: SKIP (no context)");
            return 77;
        }
        struct wire w = {0};
        struct wire_ids ids;
        wire_ids_init(&ids);
        wire_setup(&w, &ids);
        if (!submit(early, &w) || !vkr_context_get_object(early, ids.device)) {
            puts("venus-guest-memory: SKIP (libvulkan or an ICD could not be used)");
            vkr_context_destroy(early);
            return 77;
        }
        wire_shader_modules(&w, &ids, 0x9000, 1, 256 * 1024);
        assert(submit(early, &w));
        assert(vkr_context_get_object(early, 0x9000));
        vkr_context_destroy(early);
        wire_free(&w);
    }
    /* four pool chunks (guest RAM from 256 MiB): the arena the device's own large blocks come from; then the limits, as the guest sends them */
    for (uint32_t i = 0; i < 4; i++) {
        const struct gpud_guest_run chunk = {256 * MIB + i * GPUD_GUEST_CHUNK, GPUD_GUEST_CHUNK};
        assert(gpud_guest_pool_give(i, &chunk, 1) == 0);
    }
    gpud_guest_set_limits(UINT64_C(1) << 30, UINT64_C(512) << 20);

    struct vkr_context *ctx = vkr_context_create(300, retire, 5, "guest");
    if (!ctx) {
        puts("venus-guest-memory: SKIP (no context)");
        return 77;
    }
    struct wire w = {0};
    struct wire_ids ids;
    wire_ids_init(&ids);
    wire_setup(&w, &ids);
    if (!submit(ctx, &w) || !vkr_context_get_object(ctx, ids.device)) {
        puts("venus-guest-memory: SKIP (libvulkan or an ICD could not be used)");
        vkr_context_destroy(ctx);
        return 77;
    }
    wire_objects(&w, &ids);
    assert(submit(ctx, &w));

    /* the device's own host memory follows the guest (vkr 0208): 64 shader modules of 256 KiB, whose SPIR-V the driver copies, leave the
     * process heap where it was */
    wire_shader_modules(&w, &ids, 0x9000, 64, 256 * 1024);
    const size_t heap_before = heap_bytes();                  /* the commands are encoded: only what the renderer keeps is measured */
    assert(submit(ctx, &w));
    assert(vkr_context_get_object(ctx, 0x9000 + 63));
    const long long heap_grown = (long long)heap_bytes() - (long long)heap_before;
    printf("venus-guest-memory: 64 shader modules of 256 KiB: the heap grew %lld bytes\n", heap_grown);
    fflush(stdout);
    assert(heap_grown < 2 * (long long)MIB);
    wire_destroy_shader_modules(&w, &ids, 0x9000, 64);
    assert(submit(ctx, &w));

    /* Programs rank devices by their heaps.  Shadow of the Tomb Raider's sort: a device with a heap that is not device local first, then the one
     * with more device-local memory.  Lavapipe's one heap is all of the guest's RAM, more than any game's limit, so Venus must have both kinds.
     * The device-local heap and its budget are the game's limit; no type names the other heap, so it promises nothing a program could allocate. */
    struct wire_heap heaps[16];
    const unsigned nheaps = query_heaps(ctx, &w, &ids, heaps);
    assert(nheaps == 2);
    assert(heaps[0].device_local && heaps[0].size == UINT64_C(1) << 30 && heaps[0].budget == heaps[0].size && heaps[0].types > 0);
    assert(!heaps[1].device_local && heaps[1].size > 0 && heaps[1].budget == heaps[1].size && !heaps[1].usage && heaps[1].types == 0);
    printf("venus-guest-memory: heaps: %llu MiB device local, %llu MiB system\n",
           (unsigned long long)(heaps[0].size / MIB), (unsigned long long)(heaps[1].size / MIB));
    fflush(stdout);

    /* 64 KiB of guest memory in two runs, the second before the first in guest RAM */
    const struct gpud_guest_run runs[] = {{40 * MIB, 48 * 1024}, {8 * MIB + 16 * 1024, 16 * 1024}};
    struct gpud_guest_map *map;
    assert(gpud_guest_map_create(runs, 2, true, &map) == 0);
    gpud_guest_map_observe(map);
    const uint32_t res = 0x80000001u;
    assert(vkr_context_create_guest_resource(ctx, res, 64 * 1024, map));
    assert(gpud_guest_map_drop(map) == 0);                   /* the resource holds the pages now */

    wire_guest_fill(&w, &ids, res, 64 * 1024, 0, 0x5a5aa5a5u);
    assert(submit(ctx, &w));
    assert(vkr_context_get_object(ctx, ids.guest_memory));
    for (uint64_t at = 0; at < 48 * 1024; at += 4096)
        assert(guest_word(40 * MIB + at) == 0x5a5aa5a5u);
    assert(guest_word(8 * MIB + 16 * 1024) == 0x5a5aa5a5u && guest_word(8 * MIB + 32 * 1024 - 4) == 0x5a5aa5a5u);
    assert(guest_word(8 * MIB + 16 * 1024 - 4) == 0 && guest_word(40 * MIB + 48 * 1024) == 0);   /* nothing outside the runs */

    vkr_context_destroy_resource(ctx, res);
    assert(gpud_guest_map_state(map) == GPUD_GUEST_MAPPED);  /* the VkDeviceMemory still uses the pages */
    wire_guest_free(&w, &ids);
    assert(submit(ctx, &w));
    assert(gpud_guest_map_state(map) == GPUD_GUEST_UNMAPPED);
    assert(gpud_guest_mapped_bytes() == 4 * GPUD_GUEST_CHUNK);
    gpud_guest_map_unobserve(map);

    wire_teardown(&w, &ids);
    assert(submit(ctx, &w));
    vkr_context_destroy(ctx);
    wire_free(&w);
    for (uint32_t i = 0; i < 4; i++) assert(gpud_guest_pool_take(i) == 0);   /* the device gave every block back */
    assert(gpud_guest_mapped_bytes() == 0);
    puts("venus-guest-memory: GPU fill landed in the guest's pages through a host-pointer import; unmapped after vkFreeMemory");
    return 0;
}
