/* Descriptor heaps (vkr 0234) on a real native Vulkan driver (lavapipe), as a game uses them: descriptors made once by the driver, then copied by the program into heap memory of
 * its own, which is guest pages (a file stands for guest RAM, as in venus-guest-memory.c).  Each draw of a frame reads 8 inputs through its descriptors.  The
 * same frame through descriptor sets, each descriptor copied by a message as vkd3d-proton does without heaps, must give the same results; the messages of both are printed.
 *
 * The guest makes descriptors on its main ring, where vkr answers them in one step (vkr_descriptor_heap_answer): the answers must be the ones the generated
 * dispatcher gives, and one without room must end the ring.
 *
 * Then once more as on the PS5: the driver's memory types come twice, the second time for 32-bit addresses, and a heap takes only those (RADV).  The guest must be
 * offered one, and its pages imported as the first of the two while ps5wl_radv_import_window32 is on (Mesa 0223, whose own test is radv-heap-window.c).  Where the
 * driver cannot do that the extension must be missing.  Exits 77 when the loader or the ICD cannot be used. */
#define _GNU_SOURCE
#include "venus-heap-wire.h"
#include "gpud_guest.h"
#include "ps5wl_gpud.h"
#include "vkr_context.h"
#include "vkr_device.h"
#include "vkr_instance.h"
#include "vkr_physical_device.h"
#include "vkr_ring.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define MIB (UINT64_C(1) << 20)
#define DRAWS 1000u
#define TABLE 64u                       /* inputs; the draws take 8 each */
#define INPUT_STRIDE 256u
#define HEAP_BYTES (UINT64_C(1) << 20)
#define DATA_BYTES (UINT64_C(64) << 10)
enum { HEAP_BUFFER = 0x100, HEAP_MEMORY, DATA_BUFFER, DATA_MEMORY, HEAP_PIPELINE, TABLE_SETS = 0x1000, DRAW_SETS = 0x2000 };
enum { REPLY_RES = 0x80000001, HEAP_RES, DATA_RES, RING_RES };
enum { RING_HEAD = 0, RING_TAIL = 64, RING_STATUS = 128, RING_EXTRA = 192, RING_BUFFER = 4096, RING_BYTES = 16384, RING_PAGES = 65536 };

static int guest_fd;

static int test_reserve(void *opaque, uint64_t bytes, uint64_t alignment, void **va)
{
    (void)opaque;
    uint8_t *raw = mmap(NULL, bytes + alignment, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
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
    return mmap(va, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == va ? 0 : -EIO;
}
static int test_room(void *opaque, uint64_t bytes) { (void)opaque; (void)bytes; return 1; }
static void retire(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id) { (void)ctx_id; (void)ring_idx; (void)fence_id; }

/* ---- a driver that repeats its types for 32-bit addresses ---- */
static uint32_t real_types;             /* the types lavapipe has */
static int window32;                    /* what RADV was last told */
static unsigned window_imports, other_imports;
static PFN_vkGetInstanceProcAddr real_proc;
static PFN_vkGetPhysicalDeviceMemoryProperties real_memory_properties;
static PFN_vkGetBufferMemoryRequirements real_requirements;
static PFN_vkAllocateMemory real_allocate;

__attribute__((visibility("default"))) void ps5wl_radv_import_window32(int on) { window32 = on; }

static VKAPI_ATTR void VKAPI_CALL twice_memory_properties(VkPhysicalDevice phys, VkPhysicalDeviceMemoryProperties *props)
{
    real_memory_properties(phys, props);
    real_types = props->memoryTypeCount;
    memcpy(&props->memoryTypes[real_types], props->memoryTypes, real_types * sizeof(props->memoryTypes[0]));
    props->memoryTypeCount = 2 * real_types;
}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL twice_proc(VkInstance instance, const char *name)
{
    PFN_vkVoidFunction fn = real_proc(instance, name);
    if (strcmp(name, "vkGetPhysicalDeviceMemoryProperties")) return fn;
    real_memory_properties = (PFN_vkGetPhysicalDeviceMemoryProperties)fn;
    return (PFN_vkVoidFunction)twice_memory_properties;
}
static VkBuffer heap_buffer;
static VKAPI_ATTR void VKAPI_CALL twice_requirements(VkDevice device, VkBuffer buffer, VkMemoryRequirements *reqs)
{
    real_requirements(device, buffer, reqs);
    if (buffer == heap_buffer) reqs->memoryTypeBits <<= real_types;
}
static VKAPI_ATTR VkResult VKAPI_CALL twice_allocate(VkDevice device, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *alloc, VkDeviceMemory *memory)
{
    assert(info->memoryTypeIndex < real_types);     /* a host pointer is never of a 32-bit type */
    if (window32) window_imports++;
    else other_imports++;
    return real_allocate(device, info, alloc, memory);
}

/* ---- one program ---- */
static struct wire w;
static struct wire_ids ids;
static struct vkr_context *ctx;
static uint8_t *reply, *heap, *data;    /* the guest's own mappings of its pages */

static bool submit(void)
{
    const bool ok = vkr_context_submit_cmd(ctx, w.p, w.n);
    wire_reset(&w);
    return ok && !vkr_context_get_fatal(ctx);
}

/* guest pages in two runs, the second before the first in guest RAM, as resource `res`; the guest's view of them */
static uint8_t *pages(uint32_t res, uint64_t at, uint64_t bytes)
{
    const struct gpud_guest_run runs[2] = {{at + bytes, bytes / 2}, {at, bytes / 2}};
    struct gpud_guest_map *map;
    assert(gpud_guest_map_create(runs, 2, true, &map) == 0 && vkr_context_create_guest_resource(ctx, res, bytes, map) && gpud_guest_map_drop(map) == 0);
    uint8_t *view = mmap(NULL, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(view != MAP_FAILED);
    for (unsigned i = 0; i < 2; i++)
        assert(mmap(view + i * bytes / 2, bytes / 2, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, guest_fd, (off_t)runs[i].addr) != MAP_FAILED);
    memset(view, 0, bytes);
    return view;
}

#define ASK(encode, ...) do { encode(&w, &ids, REPLY_RES, DATA_BYTES, ##__VA_ARGS__); assert(submit()); } while (0)

static uint32_t memory_type(uint64_t buffer)
{
    heap_wire_types_query(&w, &ids, REPLY_RES, DATA_BYTES, buffer);
    assert(submit());
    const uint32_t types = wire_buffer_types_reply(reply, DATA_BYTES);
    assert(types);
    return (uint32_t)__builtin_ctz(types);
}

static uint64_t address_of(uint64_t buffer)
{
    ASK(heap_wire_address_query, buffer);
    const uint64_t address = heap_wire_address_reply(reply, DATA_BYTES);
    assert(address);
    return address;
}

static uint32_t input(uint32_t draw, uint32_t slot) { return (draw * 7 + slot * 5 + draw / 9) % TABLE; }

static void check_results(void)
{
    const uint32_t *results = (const uint32_t *)data;
    for (uint32_t i = 0; i < DRAWS; i++) {
        uint32_t sum = 0;
        for (uint32_t k = 0; k < HEAP_WIRE_INPUTS; k++) sum = sum * 3 + 1000 + input(i, k);
        assert(results[i] == sum);
    }
    memset(data, 0, HEAP_WIRE_RESULTS);
}

/* The commands in `w` as the guest puts them on its ring at `at`, up to the end of the ring's buffer; true once the head is behind them, false when the ring ended. */
static bool ring_put(uint8_t *mem, uint32_t *at)
{
    assert(*at + w.n <= RING_BYTES);
    memcpy(mem + RING_BUFFER + *at, w.p, w.n);
    *at += (uint32_t)w.n;
    wire_reset(&w);
    __atomic_store_n((uint32_t *)(mem + RING_TAIL), *at, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 100000; i++) {
        if (__atomic_load_n((uint32_t *)(mem + RING_HEAD), __ATOMIC_ACQUIRE) == *at) return true;
        if (__atomic_load_n((uint32_t *)(mem + RING_STATUS), __ATOMIC_ACQUIRE) & VK_RING_STATUS_FATAL_BIT_MESA) return false;
        nanosleep(&(struct timespec){ .tv_nsec = 100000 }, NULL);
    }
    assert(!"the ring did not answer");
    return false;
}

static void answers_on_the_ring(uint64_t address)
{
    enum { ANSWER = 512, BYTES = 256, ROUNDS = 12 };
    static uint8_t want[ANSWER];
    uint8_t *const mem = pages(RING_RES, 40 * MIB, RING_PAGES), *const answer = reply + 1024;
    const struct vkr_ring_layout layout = {
        .resource = vkr_context_get_resource(ctx, RING_RES), .head = { RING_HEAD, RING_HEAD + 4 }, .tail = { RING_TAIL, RING_TAIL + 4 },
        .status = { RING_STATUS, RING_STATUS + 4 }, .buffer = { RING_BUFFER, RING_BUFFER + RING_BYTES }, .extra = { RING_EXTRA, RING_EXTRA + 64 },
    };
    struct vkr_ring *const ring = vkr_ring_create(&layout, ctx, UINT64_C(1) << 40);
    assert(ring);
    ring->id = 7;
    list_add(&ring->head, &ctx->rings);
    vkr_ring_start(ring);
    uint32_t at = 0;
    for (unsigned i = 0; i < ROUNDS * HEAP_WIRE_KINDS; i++) {
        const unsigned kind = i % HEAP_WIRE_KINDS;
        const uint64_t place = address + i / HEAP_WIRE_KINDS * 256;
        memset(answer, 0x5a, ANSWER);
        heap_wire_kind_query(&w, &ids, REPLY_RES, 1024, ANSWER, kind, place, BYTES);
        assert(submit());
        memcpy(want, answer, ANSWER);
        memset(answer, 0x5a, ANSWER);
        heap_wire_kind_query(&w, &ids, REPLY_RES, 1024, ANSWER, kind, place, BYTES);
        assert(ring_put(mem, &at) && !memcmp(want, answer, ANSWER));
    }
    memset(answer, 0x5a, ANSWER);
    heap_wire_kind_query(&w, &ids, REPLY_RES, 1024, ANSWER, HEAP_WIRE_UNIFORM, address, 1);
    assert(!ring_put(mem, &at) && vkr_context_get_fatal(ctx));
    for (unsigned i = 0; i < ANSWER; i++) assert(answer[i] == 0x5a);
    assert(vkr_ring_stop(ring));
    vkr_ring_destroy(ring);
    munmap(mem, RING_PAGES);
    printf("venus-descriptor-heap: %u descriptors made on the ring, as the dispatcher makes them\n", ROUNDS * HEAP_WIRE_KINDS);
}

/* false: libvulkan or an ICD could not be used */
static bool program(uint32_t ctx_id, bool twice)
{
    ctx = vkr_context_create(ctx_id, retire, 5, "heap");
    if (!ctx) return false;
    wire_ids_init(&ids);
    heap_wire_instance(&w, &ids);
    if (!submit() || !vkr_context_get_object(ctx, ids.instance)) return false;
    if (twice) {
        struct vkr_instance *instance = vkr_context_get_object(ctx, ids.instance);
        real_proc = instance->get_proc_addr;
        instance->get_proc_addr = twice_proc;
    }
    heap_wire_device(&w, &ids);
    if (!submit() || !vkr_context_get_object(ctx, ids.device)) return false;
    struct vkr_device *dev = vkr_context_get_object(ctx, ids.device);
    if (twice) {
        real_requirements = dev->proc_table.GetBufferMemoryRequirements;
        dev->proc_table.GetBufferMemoryRequirements = twice_requirements;
        real_allocate = dev->proc_table.AllocateMemory;
        dev->proc_table.AllocateMemory = twice_allocate;
    }

    reply = pages(REPLY_RES, 8 * MIB, DATA_BYTES);
    ASK(heap_wire_extensions_query);
    assert(heap_wire_extension(reply, DATA_BYTES, "VK_EXT_descriptor_heap") == 1);
    assert(heap_wire_extension(reply, DATA_BYTES, "VK_KHR_shader_untyped_pointers") == 1);
    assert(heap_wire_extension(reply, DATA_BYTES, "VK_EXT_mesh_shader") == 0);

    heap = pages(HEAP_RES, 16 * MIB, HEAP_BYTES);
    data = pages(DATA_RES, 32 * MIB, DATA_BYTES);
    heap_wire_buffer(&w, &ids, HEAP_BUFFER, HEAP_BYTES, 1);
    heap_wire_buffer(&w, &ids, DATA_BUFFER, DATA_BYTES, 0);
    assert(submit());
    heap_buffer = ((struct vkr_object *)vkr_context_get_object(ctx, HEAP_BUFFER))->handle.buffer;
    heap_wire_memory(&w, &ids, HEAP_BUFFER, HEAP_MEMORY, HEAP_RES, HEAP_BYTES, memory_type(HEAP_BUFFER));
    heap_wire_memory(&w, &ids, DATA_BUFFER, DATA_MEMORY, DATA_RES, DATA_BYTES, memory_type(DATA_BUFFER));
    assert(submit() && vkr_context_get_object(ctx, HEAP_MEMORY) && vkr_context_get_object(ctx, DATA_MEMORY));
    if (twice) assert(window_imports == 1 && other_imports == 1 && !window32);

    ASK(heap_wire_size_query);
    const uint64_t size = heap_wire_size_reply(reply, DATA_BYTES);
    assert(size && size <= 64);
    const uint32_t stride = 64;
    heap_wire_pipelines(&w, &ids, HEAP_PIPELINE, stride, TABLE / HEAP_WIRE_INPUTS + DRAWS);
    heap_wire_sets(&w, &ids, TABLE_SETS, TABLE / HEAP_WIRE_INPUTS, DATA_BUFFER, INPUT_STRIDE, 1);
    heap_wire_sets(&w, &ids, DRAW_SETS, DRAWS, DATA_BUFFER, INPUT_STRIDE, 0);
    assert(submit() && vkr_context_get_object(ctx, HEAP_PIPELINE) && vkr_context_get_object(ctx, ids.pipeline));
    for (uint32_t i = 0; i < TABLE; i++) *(uint32_t *)(data + HEAP_WIRE_RESULTS + i * INPUT_STRIDE) = 1000 + i;

    /* the descriptors, made by the driver one round trip each: the program's own copies of them */
    static uint8_t table[TABLE][64];
    const uint64_t data_address = address_of(DATA_BUFFER);
    ASK(heap_wire_descriptor_query, data_address, HEAP_WIRE_RESULTS, size);
    assert(heap_wire_descriptor_reply(reply, DATA_BYTES, heap, size));
    for (uint32_t i = 0; i < TABLE; i++) {
        ASK(heap_wire_descriptor_query, data_address + HEAP_WIRE_RESULTS + i * INPUT_STRIDE, 4, size);
        assert(heap_wire_descriptor_reply(reply, DATA_BYTES, table[i], size));
    }

    /* a frame without heaps: a message a descriptor */
    unsigned copies = 0;
    for (uint32_t i = 0; i < DRAWS; i++)
        for (uint32_t k = 0; k < HEAP_WIRE_INPUTS; k++, copies++)
            heap_wire_copy(&w, &ids, TABLE_SETS, DRAW_SETS + i, k, input(i, k));
    const size_t copy_bytes = w.n;
    heap_wire_frame_sets(&w, &ids, DRAW_SETS, DRAWS);
    assert(submit());
    check_results();

    /* the frame with them: the program writes its heap */
    const uint64_t heap_address = address_of(HEAP_BUFFER);
    for (uint32_t i = 0; i < DRAWS; i++)
        for (uint32_t k = 0; k < HEAP_WIRE_INPUTS; k++)
            memcpy(heap + (1 + i * HEAP_WIRE_INPUTS + k) * stride, table[input(i, k)], size);
    heap_wire_frame_heap(&w, &ids, HEAP_PIPELINE, heap_address, HEAP_BYTES, 0, DRAWS);
    assert(submit());
    check_results();
    printf("venus-descriptor-heap: %s: %u draws of %u descriptors, same results: %u messages (%zu bytes) with descriptor sets, 0 with a heap\n",
           twice ? "32-bit types" : "plain", DRAWS, HEAP_WIRE_INPUTS, copies, copy_bytes);

    /* a reply without room for the driver's descriptor: the context ends, nothing is written past it */
    if (twice) {
        answers_on_the_ring(data_address);
    } else {
        heap_wire_descriptor_query(&w, &ids, REPLY_RES, DATA_BYTES, data_address, 4, size - 1);
        assert(!submit());
    }
    vkr_context_destroy(ctx);
    munmap(reply, DATA_BYTES);
    munmap(heap, HEAP_BYTES);
    munmap(data, DATA_BYTES);
    return true;
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    char path[] = "venus-heapXXXXXX";
    guest_fd = mkstemp(path);
    assert(guest_fd >= 0 && !ftruncate(guest_fd, (off_t)(64 * MIB)));
    unlink(path);
    static const struct ps5wl_gpud_guest_ops ops = {.reserve = test_reserve, .map = test_map, .unmap = test_unmap, .room = test_room};
    assert(ps5wl_gpud_guest_enable(&ops, NULL) == 0);
    if (!program(300, false)) {
        puts("venus-descriptor-heap: SKIP (libvulkan or an ICD could not be used)");
        return 77;
    }
    assert(gpud_guest_mapped_bytes() == 0);
    assert(program(301, true));
    assert(gpud_guest_mapped_bytes() == 0);
    wire_free(&w);
    return 0;
}
