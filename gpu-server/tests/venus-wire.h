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

/* vkCreateInstance, vkEnumeratePhysicalDevices, vkCreateDevice (one queue), vkGetDeviceQueue2 */
void wire_setup(struct wire *w, const struct wire_ids *ids);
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
/* the buffer and memory of wire_guest_fill destroyed and freed */
void wire_guest_free(struct wire *w, const struct wire_ids *ids);
/* `count` shader modules of `bytes` of SPIR-V each (the compute shader of wire_objects, padded with OpNop), ids first .. first + count - 1;
 * and their destruction */
void wire_shader_modules(struct wire *w, const struct wire_ids *ids, uint64_t first, unsigned count, size_t bytes);
void wire_destroy_shader_modules(struct wire *w, const struct wire_ids *ids, uint64_t first, unsigned count);
/* vkGetPhysicalDeviceMemoryProperties2 with VK_EXT_memory_budget, its reply written to the first `size` bytes of resource `res_id` */
void wire_memory_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size);
struct wire_heap {
    uint64_t size, budget, usage;
    unsigned types;       /* memory types that allocate from it */
    int device_local;
};
/* decodes that reply: the heap count, 0 when it is malformed */
unsigned wire_memory_reply(const void *reply, size_t size, struct wire_heap heaps[16]);
/* destroy the objects of wire_objects, then the device and the instance */
void wire_teardown(struct wire *w, const struct wire_ids *ids);

#endif
