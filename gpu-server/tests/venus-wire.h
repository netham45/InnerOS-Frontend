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
};
void wire_ids_init(struct wire_ids *ids);

void wire_reset(struct wire *w);
void wire_free(struct wire *w);

/* vkCreateInstance, vkEnumeratePhysicalDevices, vkCreateDevice (one queue), vkGetDeviceQueue2 */
void wire_setup(struct wire *w, const struct wire_ids *ids);
/* a command pool and two command buffers, a buffer with memory bound, a descriptor set layout, pool and set (updated), a compute shader module, a pipeline layout and
 * pipeline, a fence */
void wire_objects(struct wire *w, const struct wire_ids *ids);
/* record a dispatch on cb[0], submit it with the fence, vkDeviceWaitIdle */
void wire_record_submit(struct wire *w, const struct wire_ids *ids);
/* destroy the objects of wire_objects, then the device and the instance */
void wire_teardown(struct wire *w, const struct wire_ids *ids);

#endif
