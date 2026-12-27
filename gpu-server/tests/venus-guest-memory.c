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
#include "vkr_linear.h"
#include "vkr_physical_device.h"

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

/* A query's reply, through a reply stream in guest pages as the guest's driver reads it. */
typedef void query_fn(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size);
static uint8_t reply[64 * 1024];
static void query(struct vkr_context *ctx, struct wire *w, const struct wire_ids *ids, query_fn *encode)
{
    const struct gpud_guest_run run = {64 * MIB, sizeof(reply)};
    const uint32_t res = 0x80000002u;
    struct gpud_guest_map *map;
    assert(gpud_guest_map_create(&run, 1, true, &map) == 0);
    assert(vkr_context_create_guest_resource(ctx, res, run.length, map));
    assert(gpud_guest_map_drop(map) == 0);
    encode(w, ids, res, run.length);
    assert(submit(ctx, w));
    assert(pread(guest_fd, reply, sizeof(reply), (off_t)run.addr) == (ssize_t)sizeof(reply));
    vkr_context_destroy_resource(ctx, res);
}

static void query_heaps(struct vkr_context *ctx, struct wire *w, const struct wire_ids *ids, struct wire_heap heaps[16])
{
    query(ctx, w, ids, wire_memory_query);
    assert(wire_memory_reply(reply, sizeof(reply), heaps) == 2);
}

static int test_room(void *opaque, uint64_t bytes)
{
    (void)opaque;
    (void)bytes;
    return 1;
}

/* A Direct3D 12 game asks for its memory budget through DXGI, whose Vulkan context is not the one the game's memory comes from: what either allocates is
 * used in both, until it is freed, and another program's memory is not. */
static void one_budget(struct vkr_context *d3d12, struct wire *w, const struct wire_ids *ids)
{
    struct vkr_context *dxgi = vkr_context_create(310, retire, 4, "dxgi"), *other = vkr_context_create(311, retire, 5, "other");
    assert(dxgi && other);
    vkr_context_set_program(d3d12, 1000);
    vkr_context_set_program(dxgi, 1000);
    vkr_context_set_program(other, 1001);
    wire_setup(w, ids);
    assert(submit(dxgi, w));
    wire_setup(w, ids);
    assert(submit(other, w));

    struct wire_heap heaps[16];
    query_heaps(dxgi, w, ids, heaps);
    const uint64_t before = heaps[0].usage, room = heaps[0].budget - heaps[0].usage;
    wire_allocate(w, ids, 0x9100, 600 * MIB, WIRE_TYPE_LOCAL);
    assert(submit(d3d12, w) && vkr_context_get_object(d3d12, 0x9100));
    query_heaps(dxgi, w, ids, heaps);
    printf("venus-guest-memory: the game's DXGI is told that %llu MiB of %llu are used\n",
           (unsigned long long)(heaps[0].usage / MIB), (unsigned long long)(heaps[0].budget / MIB));
    fflush(stdout);
    assert(heaps[0].usage == before + 600 * MIB && heaps[0].budget - heaps[0].usage == room - 600 * MIB);
    query_heaps(other, w, ids, heaps);
    assert(heaps[0].usage == 0 && heaps[1].usage == 0);
    wire_allocate(w, ids, 0x9101, 32 * MIB, WIRE_TYPE_LOCAL);
    assert(submit(dxgi, w));
    query_heaps(d3d12, w, ids, heaps);
    assert(heaps[0].usage == before + 632 * MIB);
    vkr_context_destroy(dxgi);
    query_heaps(d3d12, w, ids, heaps);
    assert(heaps[0].usage == before + 600 * MIB);
    wire_free_memory(w, ids, 0x9100);
    assert(submit(d3d12, w));
    vkr_context_destroy(other);
}

/* RADV's answer to which one extent lies behind a VkDeviceMemory; vkr finds it by name. */
static bool one_extent;
__attribute__((visibility("default"))) int ps5wl_radv_memory_direct(VkDeviceMemory memory, uint64_t *physical, uint64_t *size)
{
    assert(memory);
    if (!one_extent) return -1;
    *physical = UINT64_C(0x120000000);
    *size = 8 * MIB;
    return 0;
}

/* A program's window image: in the display's layout and noted with its pages when the display could show its format, linear otherwise. */
static void window_image(struct vkr_context *ctx, struct wire *w, const struct wire_ids *ids, uint32_t format, bool tiled, bool one)
{
    const uint32_t width = 1920, height = 1080, res = 0x80000003u;
    const uint64_t pitch = width * 4;
    wire_window_image(w, ids, ids->guest_buffer, format, width, height);
    assert(submit(ctx, w) && vkr_context_get_object(ctx, ids->guest_buffer));
    query(ctx, w, ids, wire_image_size_query);
    const uint64_t size = wire_image_size_reply(reply, sizeof(reply));
    assert(size >= pitch * height && (!tiled || size == 8 * MIB));      /* what the guest kernel knows a screen buffer by */
    uint64_t offset, bytes;
    query(ctx, w, ids, wire_image_layout_query);
    assert(wire_image_layout_reply(reply, sizeof(reply), &offset, &bytes) == pitch && offset == 0 && bytes >= pitch * height && bytes <= size);

    const struct gpud_guest_run run = {128 * MIB, 8 * MIB};
    struct gpud_guest_map *map, *view;
    assert(gpud_guest_map_create(&run, 1, true, &map) == 0 && gpud_guest_map_child(map, &view) == 0);
    assert(vkr_context_create_guest_resource(ctx, res, run.length, map));
    struct gpud_guest_image note;
    assert(!gpud_guest_map_image(view, &note));
    one_extent = one;
    wire_window_memory(w, ids, ids->guest_buffer, ids->guest_memory, res, size, WIRE_TYPE_LOCAL);
    assert(submit(ctx, w) && vkr_context_get_object(ctx, ids->guest_memory));
    assert(gpud_guest_map_image(view, &note) == tiled);                 /* the importer's view of the pages tells it */
    if (tiled) {
        assert(note.width == width && note.height == height);
        assert(note.extent == (one ? 8 * MIB : 0) && note.physical == (one ? UINT64_C(0x120000000) : 0));
    }
    wire_destroy_image(w, ids, ids->guest_buffer);
    wire_free_memory(w, ids, ids->guest_memory);
    assert(submit(ctx, w));
    vkr_context_destroy_resource(ctx, res);
    assert(gpud_guest_map_drop(view) == 0 && gpud_guest_map_drop(map) == 0);
}

int main(void)
{
    /* the bytes of a window image: what the driver needs, never less than the rows the guest is told, whole 2 MiB from there up */
    assert(vkr_tiled_bytes(33423360, 3840, 2160) == 32 * MIB && vkr_tiled_bytes(8847360, 1920, 1080) == 10 * MIB);
    assert(vkr_tiled_bytes(65536, 64, 64) == 65536 && vkr_tiled_bytes(1572864, 700, 500) == 1572864);
    assert(vkr_tiled_layout(641, 483).rowPitch == 2816 && vkr_tiled_bytes(1000, 641, 483) == 2816 * 483);
    assert(!vkr_linear_tiled(VK_FORMAT_B8G8R8A8_UNORM, true, true) && !vkr_linear_tiled(VK_FORMAT_B8G8R8A8_UNORM, false, false));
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
    /* 256 MiB of pool chunks (guest RAM from 256 MiB): the arena the device's own large blocks come from; then the limits, as the guest sends them */
    for (uint32_t i = 0; i < 128; i++) {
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

    /* Programs rank devices and size their pools by the two kinds of heap a GPU has.  Shadow of the Tomb Raider takes a device with a heap that is
     * not device local first, then the one with more device-local memory; lavapipe's one heap is all of the guest's RAM, more than any limit.
     * The two heaps add up to the limit, each has a type (lavapipe here has one type: two for the guest), and a buffer can use both.
     * The CPU can map every type (wire_memory_reply), so Direct3D 12 games are told that the GPU shares the CPU's memory and skip copies.  One more
     * device-local type is not coherent, or they are told that the CPU's caches cover all of that memory too and ask for depth buffers the CPU can
     * write to, which vkd3d-proton refuses (tests/vkd3d-depth-buffer.c).  No buffer lists it. */
    struct wire_heap heaps[16];
    query_heaps(ctx, &w, &ids, heaps);
    assert(heaps[0].device_local && heaps[0].types == (1u << WIRE_TYPE_INCOHERENT | 1u << WIRE_TYPE_LOCAL) && heaps[0].incoherent == 1u << WIRE_TYPE_INCOHERENT);
    assert(!heaps[1].device_local && heaps[1].types == 1u << WIRE_TYPE_SYSTEM && !heaps[1].incoherent);
    assert(heaps[0].size + heaps[1].size == UINT64_C(1) << 30 && heaps[1].size == 340 * MIB);
    assert(heaps[0].budget == heaps[0].size && heaps[1].budget == heaps[1].size);
    assert(heaps[0].usage == 0 && heaps[1].usage == 64 << 10);            /* the memory of wire_objects, type 0 */
    query(ctx, &w, &ids, wire_buffer_types_query);
    assert(wire_buffer_types_reply(reply, sizeof(reply)) == (1u << WIRE_TYPE_SYSTEM | 1u << WIRE_TYPE_LOCAL));
    /* a program that takes it by its flags gets memory all the same, from the same heap */
    wire_allocate(&w, &ids, 0x9100, 8 * MIB, WIRE_TYPE_INCOHERENT);
    assert(submit(ctx, &w) && vkr_context_get_object(ctx, 0x9100));
    query_heaps(ctx, &w, &ids, heaps);
    assert(heaps[0].usage == 8 * MIB && heaps[1].usage == 64 << 10);
    wire_free_memory(&w, &ids, 0x9100);
    assert(submit(ctx, &w));
    /* both draw on the one limit: what one heap took beyond its size is gone from the other's budget, and comes back */
    wire_allocate(&w, &ids, 0x9100, 800 * MIB, WIRE_TYPE_LOCAL);
    assert(submit(ctx, &w) && vkr_context_get_object(ctx, 0x9100));
    query_heaps(ctx, &w, &ids, heaps);
    assert(heaps[0].usage == 800 * MIB && heaps[0].budget == heaps[0].size && heaps[1].budget == 224 * MIB);
    wire_free_memory(&w, &ids, 0x9100);
    assert(submit(ctx, &w));
    query_heaps(ctx, &w, &ids, heaps);
    assert(heaps[0].usage == 0 && heaps[1].usage == 64 << 10 && heaps[1].budget == heaps[1].size);
    one_budget(ctx, &w, &ids);
    /* a program that starts beside this one, with little left, is told less; this one's heaps and budget stay what it was told */
    gpud_guest_set_limits(256 * MIB, UINT64_C(512) << 20);
    struct vkr_context *late = vkr_context_create(301, retire, 4, "late");
    assert(late && late->memory_limit == 256 * MIB);
    query_heaps(ctx, &w, &ids, heaps);
    assert(heaps[0].size + heaps[1].size == UINT64_C(1) << 30 && heaps[0].budget == heaps[0].size && heaps[1].budget == heaps[1].size);
    vkr_context_destroy(late);
    printf("venus-guest-memory: heaps: %llu MiB device local, %llu MiB system, one limit\n",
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

    wire_guest_fill(&w, &ids, res, 64 * 1024, WIRE_TYPE_LOCAL, 0x5a5aa5a5u);
    assert(submit(ctx, &w));
    assert(vkr_context_get_object(ctx, ids.guest_memory));
    for (uint64_t at = 0; at < 48 * 1024; at += 4096)
        assert(guest_word(40 * MIB + at) == 0x5a5aa5a5u);
    assert(guest_word(8 * MIB + 16 * 1024) == 0x5a5aa5a5u && guest_word(8 * MIB + 32 * 1024 - 4) == 0x5a5aa5a5u);
    assert(guest_word(8 * MIB + 16 * 1024 - 4) == 0 && guest_word(40 * MIB + 48 * 1024) == 0);   /* nothing outside the runs */

    query_heaps(ctx, &w, &ids, heaps);
    assert(heaps[0].usage == 64 << 10);
    vkr_context_destroy_resource(ctx, res);
    assert(gpud_guest_map_state(map) == GPUD_GUEST_MAPPED);  /* the VkDeviceMemory still uses the pages */
    wire_guest_free(&w, &ids);
    assert(submit(ctx, &w));
    assert(gpud_guest_map_state(map) == GPUD_GUEST_UNMAPPED);
    query_heaps(ctx, &w, &ids, heaps);
    assert(heaps[0].usage == 0);
    assert(gpud_guest_mapped_bytes() == 256 * MIB);
    gpud_guest_map_unobserve(map);

    const struct vkr_physical_device *phys = (const void *)vkr_context_get_object(ctx, ids.phys);
    if (phys->linear_memory_types) {
        window_image(ctx, &w, &ids, VK_FORMAT_B8G8R8A8_UNORM, true, true);
        window_image(ctx, &w, &ids, VK_FORMAT_B8G8R8A8_SRGB, true, false);
        window_image(ctx, &w, &ids, VK_FORMAT_R8G8B8A8_UNORM, true, true);
        window_image(ctx, &w, &ids, VK_FORMAT_A2R10G10B10_UNORM_PACK32, false, true);
        puts("venus-guest-memory: window images are in the display's layout and say so");
    } else {
        puts("venus-guest-memory: window images SKIPPED: the driver exports dma-bufs itself (PS5WL_NO_EXTERNAL_FD=true hides that)");
    }

    wire_teardown(&w, &ids);
    assert(submit(ctx, &w));
    vkr_context_destroy(ctx);
    wire_free(&w);
    for (uint32_t i = 0; i < 128; i++) assert(gpud_guest_pool_take(&(uint32_t){i}, 0) == 0);   /* the device gave every block back */
    assert(gpud_guest_mapped_bytes() == 0);
    puts("venus-guest-memory: GPU fill landed in the guest's pages through a host-pointer import; unmapped after vkFreeMemory");
    return 0;
}
