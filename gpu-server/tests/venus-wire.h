/* Guest-side Venus command streams for tests/venus-context-lifecycle.c, built with the Venus driver's own generated encoders (tests/venus-wire.c).  Plain C types only:
 * the encoder side is compiled against Mesa's newer Vulkan headers and the renderer side against the system's, so no Vulkan type crosses this interface. */
#ifndef VENUS_WIRE_H
#define VENUS_WIRE_H

#include <stddef.h>
#include <stdint.h>

struct wire {
    uint8_t *p;
    size_t n, cap;
};

/* the guest's object ids in one context */
struct wire_ids {
    uint64_t instance, phys, device, queue, pool, cb[2], buffer, memory, dsl, dpool, dset, shader, playout, pipeline, fence;
    uint64_t guest_buffer, guest_memory;
};
void wire_ids_init(struct wire_ids *ids);

void wire_reset(struct wire *w);
void wire_free(struct wire *w);

/* vkCreateInstance, vkEnumeratePhysicalDevices, vkCreateDevice (one queue), vkGetDeviceQueue2; as the program `name` on the engine `engine` */
void wire_setup(struct wire *w, const struct wire_ids *ids);
void wire_setup_as(struct wire *w, const struct wire_ids *ids, const char *name, const char *engine);
/* a command pool and two command buffers, a buffer with memory bound, a descriptor set layout, pool and set (updated), a compute shader module, a pipeline layout and
 * pipeline, a fence */
void wire_objects(struct wire *w, const struct wire_ids *ids);
/* record a dispatch on cb[0], submit it with the fence, vkWaitForFences */
void wire_record_submit(struct wire *w, const struct wire_ids *ids);
/* guest memory (tests/venus-guest-memory.c): vkAllocateMemory of `size` bytes, type `type`, importing resource `res_id` (VkImportMemoryResourceInfoMESA), bound to a
 * buffer that cb[1] fills with `pattern`; submitted with the fence (reset first) and waited for */
void wire_guest_fill(struct wire *w, const struct wire_ids *ids, uint32_t res_id, uint64_t size, uint32_t type, uint32_t pattern);
/* cb[1] fills the buffer of wire_guest_fill again with `pattern`, submitted with the fence (reset first) and waited for */
void wire_guest_refill(struct wire *w, const struct wire_ids *ids, uint32_t pattern);
/* Work only this program could let run: cb[1] fills the buffer of wire_guest_fill with `pattern` behind a timeline semaphore nobody signals (and a second
 * submission waits for what the first would signal), or behind an event nobody sets, which the GPU resets first; with WIRE_GPU_EVENT another command
 * buffer, not submitted, sets that event.  Submitted with the fence (reset first), not waited for.  `id`: the semaphore or event. */
enum wire_stuck { WIRE_SEMAPHORE, WIRE_EVENT, WIRE_GPU_EVENT };
void wire_stuck_fill(struct wire *w, const struct wire_ids *ids, uint64_t id, enum wire_stuck behind, uint32_t pattern);
/* the buffer and memory of wire_guest_fill destroyed and freed */
void wire_guest_free(struct wire *w, const struct wire_ids *ids);
/* `count` shader modules of `bytes` of SPIR-V each (the compute shader of wire_objects, padded with OpNop), ids first .. first + count - 1;
 * and their destruction */
void wire_shader_modules(struct wire *w, const struct wire_ids *ids, uint64_t first, unsigned count, size_t bytes);
void wire_destroy_shader_modules(struct wire *w, const struct wire_ids *ids, uint64_t first, unsigned count);
/* Queries whose replies go to the first `size` bytes of resource `res_id`, and the decoders of those replies.
 * vkGetPhysicalDeviceMemoryProperties2 with VK_EXT_memory_budget: the heap count, 0 when the reply is malformed */
struct wire_heap {
    uint64_t size, budget, usage;
    uint32_t types;       /* the memory types that allocate from it, as bits */
    uint32_t gpu_only;    /* those the CPU cannot reach */
    int device_local;
};
/* the types a guest sees over lavapipe, which has one */
enum { WIRE_TYPE_SYSTEM, WIRE_TYPE_GPU_ONLY, WIRE_TYPE_LOCAL };
void wire_memory_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size);
unsigned wire_memory_reply(const void *reply, size_t size, struct wire_heap heaps[16]);
/* vkGetBufferMemoryRequirements of the buffer of wire_objects: its memoryTypeBits */
void wire_buffer_types_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size);
uint32_t wire_buffer_types_reply(const void *reply, size_t size);
/* vkAllocateMemory of `size` bytes, type `type`, imported from nowhere, as object `id`; vkFreeMemory of it */
void wire_allocate(struct wire *w, const struct wire_ids *ids, uint64_t id, uint64_t size, uint32_t type);
void wire_free_memory(struct wire *w, const struct wire_ids *ids, uint64_t id);
/* An image as Mesa's window system code makes one for a swapchain: VkFormat `format`, a DRM format modifier list of LINEAR alone, shared as a
 * dma-buf, object `id`; then a dedicated allocation of `size` bytes on the guest pages of resource `res_id`, object `memory`, bound to it. */
void wire_window_image(struct wire *w, const struct wire_ids *ids, uint64_t id, uint32_t format, uint32_t width, uint32_t height);
void wire_window_memory(struct wire *w, const struct wire_ids *ids, uint64_t id, uint64_t memory, uint32_t res_id, uint64_t size, uint32_t type);
void wire_destroy_image(struct wire *w, const struct wire_ids *ids, uint64_t id);
/* vkGetImageMemoryRequirements of the image named by ids->guest_buffer: its size; vkGetImageSubresourceLayout of its plane 0 */
void wire_image_size_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size);
uint64_t wire_image_size_reply(const void *reply, size_t size);
void wire_image_layout_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size);
uint64_t wire_image_layout_reply(const void *reply, size_t size, uint64_t *offset, uint64_t *bytes);   /* the row pitch */
/* The same image for programs that also copy (tests/venus-alias-pages.c).  pitch 0: as the program that draws it makes it, a list of LINEAR alone;
 * else as another program that was given the image describes it: LINEAR rows of `pitch` bytes. */
void wire_shared_image(struct wire *w, const struct wire_ids *ids, uint64_t id, uint32_t format, uint32_t width, uint32_t height, uint64_t pitch);
/* A buffer `id` of `size` bytes to copy to and from, over the guest pages of resource `res_id` (memory object `memory`) */
void wire_pages_buffer(struct wire *w, const struct wire_ids *ids, uint64_t id, uint64_t memory, uint32_t res_id, uint64_t size, uint32_t type);
/* cb[1] copies the packed 4-byte pixels of the buffer to the whole image (to_image) or back, taking the image over from the other users of its memory
 * and handing it back, or, with first, making its layout; submitted with the fence (reset first) and waited for */
void wire_copy_image(struct wire *w, const struct wire_ids *ids, uint64_t image, uint64_t buffer, uint32_t width, uint32_t height, int to_image, int first);
void wire_destroy_buffer(struct wire *w, const struct wire_ids *ids, uint64_t id);
/* destroy the objects of wire_objects, then the device and the instance */
void wire_teardown(struct wire *w, const struct wire_ids *ids);

#endif
