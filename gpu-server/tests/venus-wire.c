/* Guest-side Venus wire for the lifecycle test: the Venus driver's generated protocol encoders (Mesa's src/virtio/venus-protocol), over the shim in
 * venus-driver-shim/vn_cs.h.  See venus-wire.h. */
#include "venus-wire.h"

#include "vn_protocol_driver.h"

#include <stdlib.h>
#include <string.h>

#define H(id) ((uintptr_t)(id))

void wire_ids_init(struct wire_ids *ids)
{
    *ids = (struct wire_ids){ .instance = 1, .phys = 2, .device = 3, .queue = 4, .pool = 5, .cb = { 6, 7 }, .buffer = 8, .memory = 9, .dsl = 10, .dpool = 11,
                              .dset = 12, .shader = 13, .playout = 14, .pipeline = 15, .fence = 16,
                              .guest_buffer = 17, .guest_memory = 18 };
}
void wire_reset(struct wire *w) { w->n = 0; }
void wire_free(struct wire *w)
{
    free(w->p);
    *w = (struct wire){ 0 };
}

/* an encoder that appends to the wire */
static struct vn_cs_encoder begin(struct wire *w)
{
    return (struct vn_cs_encoder){ .data = w->p, .len = w->n, .cap = w->cap };
}
static void end(struct wire *w, struct vn_cs_encoder *enc)
{
    w->p = enc->data;
    w->n = enc->len;
    w->cap = enc->cap;
}

void wire_setup(struct wire *w, const struct wire_ids *ids)
{
    wire_setup_as(w, ids, "venus-context-lifecycle", NULL);
}

void wire_setup_as(struct wire *w, const struct wire_ids *ids, const char *name, const char *engine)
{
    struct vn_cs_encoder enc = begin(w);
    const VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = name, .pEngineName = engine, .apiVersion = VK_API_VERSION_1_1 };
    const VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance instance = (VkInstance)H(ids->instance);
    vn_encode_vkCreateInstance(&enc, 0, &ici, NULL, &instance);

    uint32_t count = 1;
    VkPhysicalDevice phys = (VkPhysicalDevice)H(ids->phys);
    vn_encode_vkEnumeratePhysicalDevices(&enc, 0, instance, &count, &phys);

    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &priority };
    const VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci };
    VkDevice device = (VkDevice)H(ids->device);
    vn_encode_vkCreateDevice(&enc, 0, phys, &dci, NULL, &device);

    const VkDeviceQueueTimelineInfoMESA timeline = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_TIMELINE_INFO_MESA, .ringIdx = 1 };
    const VkDeviceQueueInfo2 qi = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2, .pNext = &timeline, .queueFamilyIndex = 0, .queueIndex = 0 };
    VkQueue queue = (VkQueue)H(ids->queue);
    vn_encode_vkGetDeviceQueue2(&enc, 0, device, &qi, &queue);
    end(w, &enc);
}

/* a compute shader that returns: OpCapability Shader, OpMemoryModel Logical GLSL450, OpEntryPoint GLCompute %3 "main", OpExecutionMode %3 LocalSize 1 1 1, a void function */
static const uint32_t spirv[] = {
    0x07230203, 0x00010000, 0, 5, 0,
    0x00020011, 1,
    0x0003000e, 0, 1,
    0x0005000f, 5, 3, 0x6e69616d, 0,
    0x00060010, 3, 17, 1, 1, 1,
    0x00020013, 1,
    0x00030021, 2, 1,
    0x00050036, 1, 3, 0, 2,
    0x000200f8, 4,
    0x000100fd,
    0x00010038,
};

void wire_objects(struct wire *w, const struct wire_ids *ids)
{
    struct vn_cs_encoder enc = begin(w);
    const VkDevice device = (VkDevice)H(ids->device);

    const VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = 0 };
    VkCommandPool pool = (VkCommandPool)H(ids->pool);
    vn_encode_vkCreateCommandPool(&enc, 0, device, &pci, NULL, &pool);
    const VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2 };
    VkCommandBuffer cbs[2] = { (VkCommandBuffer)H(ids->cb[0]), (VkCommandBuffer)H(ids->cb[1]) };
    vn_encode_vkAllocateCommandBuffers(&enc, 0, device, &cbai, cbs);

    const VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 65536,
                                     .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                     .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VkBuffer buffer = (VkBuffer)H(ids->buffer);
    vn_encode_vkCreateBuffer(&enc, 0, device, &bci, NULL, &buffer);
    const VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = 65536, .memoryTypeIndex = 0 };
    VkDeviceMemory memory = (VkDeviceMemory)H(ids->memory);
    vn_encode_vkAllocateMemory(&enc, 0, device, &mai, NULL, &memory);
    vn_encode_vkBindBufferMemory(&enc, 0, device, buffer, memory, 0);

    const VkDescriptorSetLayoutBinding binding = { .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT };
    const VkDescriptorSetLayoutCreateInfo dslci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &binding };
    VkDescriptorSetLayout dsl = (VkDescriptorSetLayout)H(ids->dsl);
    vn_encode_vkCreateDescriptorSetLayout(&enc, 0, device, &dslci, NULL, &dsl);
    const VkDescriptorPoolSize psize = { .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 4 };
    const VkDescriptorPoolCreateInfo dpci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 4, .poolSizeCount = 1, .pPoolSizes = &psize };
    VkDescriptorPool dpool = (VkDescriptorPool)H(ids->dpool);
    vn_encode_vkCreateDescriptorPool(&enc, 0, device, &dpci, NULL, &dpool);
    const VkDescriptorSetAllocateInfo dsai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dpool, .descriptorSetCount = 1, .pSetLayouts = &dsl };
    VkDescriptorSet dset = (VkDescriptorSet)H(ids->dset);
    vn_encode_vkAllocateDescriptorSets(&enc, 0, device, &dsai, &dset);
    const VkDescriptorBufferInfo dbi = { .buffer = buffer, .offset = 0, .range = VK_WHOLE_SIZE };
    const VkWriteDescriptorSet write = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = dset, .dstBinding = 0, .descriptorCount = 1,
                                         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi };
    vn_encode_vkUpdateDescriptorSets(&enc, 0, device, 1, &write, 0, NULL);

    const VkShaderModuleCreateInfo smci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(spirv), .pCode = spirv };
    VkShaderModule shader = (VkShaderModule)H(ids->shader);
    vn_encode_vkCreateShaderModule(&enc, 0, device, &smci, NULL, &shader);
    const VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl };
    VkPipelineLayout playout = (VkPipelineLayout)H(ids->playout);
    vn_encode_vkCreatePipelineLayout(&enc, 0, device, &plci, NULL, &playout);
    const VkComputePipelineCreateInfo cpci = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                               .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader, .pName = "main" },
                                               .layout = playout, .basePipelineIndex = -1 };
    VkPipeline pipeline = (VkPipeline)H(ids->pipeline);
    vn_encode_vkCreateComputePipelines(&enc, 0, device, VK_NULL_HANDLE, 1, &cpci, NULL, &pipeline);

    const VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence = (VkFence)H(ids->fence);
    vn_encode_vkCreateFence(&enc, 0, device, &fci, NULL, &fence);
    end(w, &enc);
}

void wire_record_submit(struct wire *w, const struct wire_ids *ids)
{
    struct vn_cs_encoder enc = begin(w);
    const VkDevice device = (VkDevice)H(ids->device);
    const VkCommandBuffer cb = (VkCommandBuffer)H(ids->cb[0]);
    const VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vn_encode_vkBeginCommandBuffer(&enc, 0, cb, &bi);
    vn_encode_vkCmdBindPipeline(&enc, 0, cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipeline)H(ids->pipeline));
    const VkDescriptorSet dset = (VkDescriptorSet)H(ids->dset);
    vn_encode_vkCmdBindDescriptorSets(&enc, 0, cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipelineLayout)H(ids->playout), 0, 1, &dset, 0, NULL);
    vn_encode_vkCmdDispatch(&enc, 0, cb, 1, 1, 1);
    vn_encode_vkEndCommandBuffer(&enc, 0, cb);
    const VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    vn_encode_vkQueueSubmit(&enc, 0, (VkQueue)H(ids->queue), 1, &si, (VkFence)H(ids->fence));
    const VkFence fence = (VkFence)H(ids->fence);
    vn_encode_vkWaitForFences(&enc, 0, device, 1, &fence, VK_TRUE, UINT64_MAX);   /* the renderer refuses vkDeviceWaitIdle and vkQueueWaitIdle */
    end(w, &enc);
}

void wire_guest_fill(struct wire *w, const struct wire_ids *ids, uint32_t res_id, uint64_t size, uint32_t type, uint32_t pattern)
{
    struct vn_cs_encoder enc = begin(w);
    const VkDevice device = (VkDevice)H(ids->device);
    const VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                                     .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VkBuffer buffer = (VkBuffer)H(ids->guest_buffer);
    vn_encode_vkCreateBuffer(&enc, 0, device, &bci, NULL, &buffer);
    const VkImportMemoryResourceInfoMESA import = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_RESOURCE_INFO_MESA, .resourceId = res_id };
    const VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import, .allocationSize = size, .memoryTypeIndex = type };
    VkDeviceMemory memory = (VkDeviceMemory)H(ids->guest_memory);
    vn_encode_vkAllocateMemory(&enc, 0, device, &mai, NULL, &memory);
    vn_encode_vkBindBufferMemory(&enc, 0, device, buffer, memory, 0);
    const VkCommandBuffer cb = (VkCommandBuffer)H(ids->cb[1]);
    const VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    vn_encode_vkBeginCommandBuffer(&enc, 0, cb, &bi);
    vn_encode_vkCmdFillBuffer(&enc, 0, cb, buffer, 0, VK_WHOLE_SIZE, pattern);
    vn_encode_vkEndCommandBuffer(&enc, 0, cb);
    const VkFence fence = (VkFence)H(ids->fence);
    vn_encode_vkResetFences(&enc, 0, device, 1, &fence);
    const VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    vn_encode_vkQueueSubmit(&enc, 0, (VkQueue)H(ids->queue), 1, &si, fence);
    vn_encode_vkWaitForFences(&enc, 0, device, 1, &fence, VK_TRUE, UINT64_MAX);
    end(w, &enc);
}

void wire_guest_refill(struct wire *w, const struct wire_ids *ids, uint32_t pattern)
{
    struct vn_cs_encoder enc = begin(w);
    const VkDevice device = (VkDevice)H(ids->device);
    const VkCommandBuffer cb = (VkCommandBuffer)H(ids->cb[1]);
    const VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    vn_encode_vkBeginCommandBuffer(&enc, 0, cb, &bi);
    vn_encode_vkCmdFillBuffer(&enc, 0, cb, (VkBuffer)H(ids->guest_buffer), 0, VK_WHOLE_SIZE, pattern);
    vn_encode_vkEndCommandBuffer(&enc, 0, cb);
    const VkFence fence = (VkFence)H(ids->fence);
    vn_encode_vkResetFences(&enc, 0, device, 1, &fence);
    const VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    vn_encode_vkQueueSubmit(&enc, 0, (VkQueue)H(ids->queue), 1, &si, fence);
    vn_encode_vkWaitForFences(&enc, 0, device, 1, &fence, VK_TRUE, UINT64_MAX);
    end(w, &enc);
}

void wire_stuck_fill(struct wire *w, const struct wire_ids *ids, uint64_t id, enum wire_stuck behind, uint32_t pattern)
{
    struct vn_cs_encoder enc = begin(w);
    const VkDevice device = (VkDevice)H(ids->device);
    const VkCommandBuffer cb = (VkCommandBuffer)H(ids->cb[1]);
    const VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VkSemaphore semaphore = (VkSemaphore)H(id);
    VkEvent event = (VkEvent)H(id);
    if (behind == WIRE_SEMAPHORE) {
        const VkSemaphoreTypeCreateInfo type = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE };
        const VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type };
        vn_encode_vkCreateSemaphore(&enc, 0, device, &sci, NULL, &semaphore);
    } else {
        const VkEventCreateInfo eci = { .sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO };
        vn_encode_vkCreateEvent(&enc, 0, device, &eci, NULL, &event);
    }
    if (behind == WIRE_GPU_EVENT) {
        const VkCommandBuffer setter = (VkCommandBuffer)H(ids->cb[0]);
        vn_encode_vkBeginCommandBuffer(&enc, 0, setter, &bi);
        vn_encode_vkCmdSetEvent(&enc, 0, setter, event, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        vn_encode_vkEndCommandBuffer(&enc, 0, setter);
    }
    vn_encode_vkBeginCommandBuffer(&enc, 0, cb, &bi);
    if (behind != WIRE_SEMAPHORE) {
        vn_encode_vkCmdResetEvent(&enc, 0, cb, event, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        vn_encode_vkCmdWaitEvents(&enc, 0, cb, 1, &event, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, NULL, 0, NULL, 0, NULL);
    }
    vn_encode_vkCmdFillBuffer(&enc, 0, cb, (VkBuffer)H(ids->guest_buffer), 0, VK_WHOLE_SIZE, pattern);
    vn_encode_vkEndCommandBuffer(&enc, 0, cb);
    const VkFence fence = (VkFence)H(ids->fence);
    vn_encode_vkResetFences(&enc, 0, device, 1, &fence);
    const uint64_t one = 1, two = 2;
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkTimelineSemaphoreSubmitInfo values[2] = {
        { .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &one,
          .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &two },
        { .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &two },
    };
    const VkSubmitInfo behind_semaphore[2] = {
        { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &values[0], .waitSemaphoreCount = 1, .pWaitSemaphores = &semaphore, .pWaitDstStageMask = &stage,
          .commandBufferCount = 1, .pCommandBuffers = &cb, .signalSemaphoreCount = 1, .pSignalSemaphores = &semaphore },
        { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &values[1], .waitSemaphoreCount = 1, .pWaitSemaphores = &semaphore, .pWaitDstStageMask = &stage },
    };
    const VkSubmitInfo behind_event = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    if (behind == WIRE_SEMAPHORE)
        vn_encode_vkQueueSubmit(&enc, 0, (VkQueue)H(ids->queue), 2, behind_semaphore, fence);
    else
        vn_encode_vkQueueSubmit(&enc, 0, (VkQueue)H(ids->queue), 1, &behind_event, fence);
    end(w, &enc);
}

void wire_guest_free(struct wire *w, const struct wire_ids *ids)
{
    struct vn_cs_encoder enc = begin(w);
    const VkDevice device = (VkDevice)H(ids->device);
    vn_encode_vkDestroyBuffer(&enc, 0, device, (VkBuffer)H(ids->guest_buffer), NULL);
    vn_encode_vkFreeMemory(&enc, 0, device, (VkDeviceMemory)H(ids->guest_memory), NULL);
    end(w, &enc);
}

void wire_shader_modules(struct wire *w, const struct wire_ids *ids, uint64_t first, unsigned count, size_t bytes)
{
    const size_t words = bytes / 4;
    uint32_t *code = calloc(words, 4);
    if (!code) return;
    memcpy(code, spirv, sizeof(spirv));
    for (size_t i = sizeof(spirv) / 4; i < words; i++) code[i] = 1u << 16;   /* OpNop, word count 1 */
    for (unsigned i = 0; i < count; i++) {
        struct vn_cs_encoder enc = begin(w);
        const VkShaderModuleCreateInfo smci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = words * 4, .pCode = code };
        VkShaderModule module = (VkShaderModule)H(first + i);
        vn_encode_vkCreateShaderModule(&enc, 0, (VkDevice)H(ids->device), &smci, NULL, &module);
        end(w, &enc);
    }
    free(code);
}

void wire_destroy_shader_modules(struct wire *w, const struct wire_ids *ids, uint64_t first, unsigned count)
{
    struct vn_cs_encoder enc = begin(w);
    for (unsigned i = 0; i < count; i++)
        vn_encode_vkDestroyShaderModule(&enc, 0, (VkDevice)H(ids->device), (VkShaderModule)H(first + i), NULL);
    end(w, &enc);
}

static void reply_to(struct vn_cs_encoder *enc, uint32_t res_id, size_t size)
{
    const VkCommandStreamDescriptionMESA stream = { .resourceId = res_id, .offset = 0, .size = size };
    vn_encode_vkSetReplyCommandStreamMESA(enc, 0, &stream);
}

void wire_memory_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size)
{
    struct vn_cs_encoder enc = begin(w);
    reply_to(&enc, res_id, size);
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT };
    VkPhysicalDeviceMemoryProperties2 props = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, .pNext = &budget };
    vn_encode_vkGetPhysicalDeviceMemoryProperties2(&enc, VK_COMMAND_GENERATE_REPLY_BIT_EXT, (VkPhysicalDevice)H(ids->phys), &props);
    end(w, &enc);
}

unsigned wire_memory_reply(const void *reply, size_t size, struct wire_heap heaps[16])
{
    struct vn_cs_decoder dec = { .cur = reply, .end = (const uint8_t *)reply + size };
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT };
    VkPhysicalDeviceMemoryProperties2 props = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, .pNext = &budget };
    vn_decode_vkGetPhysicalDeviceMemoryProperties2_reply(&dec, VK_NULL_HANDLE, &props);
    const VkPhysicalDeviceMemoryProperties *m = &props.memoryProperties;
    if (dec.fatal || m->memoryHeapCount > VK_MAX_MEMORY_HEAPS || m->memoryTypeCount > VK_MAX_MEMORY_TYPES) return 0;
    for (uint32_t i = 0; i < m->memoryHeapCount; i++)
        heaps[i] = (struct wire_heap){ .size = m->memoryHeaps[i].size, .budget = budget.heapBudget[i], .usage = budget.heapUsage[i],
                                       .device_local = (m->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0 };
    for (uint32_t i = 0; i < m->memoryTypeCount; i++) {
        const VkMemoryType *t = &m->memoryTypes[i];
        if (t->heapIndex >= m->memoryHeapCount || !!(t->propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != heaps[t->heapIndex].device_local) return 0;
        heaps[t->heapIndex].types |= 1u << i;
        if (!(t->propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) heaps[t->heapIndex].gpu_only |= 1u << i;
    }
    return m->memoryHeapCount;
}

void wire_buffer_types_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size)
{
    struct vn_cs_encoder enc = begin(w);
    reply_to(&enc, res_id, size);
    VkMemoryRequirements reqs = { 0 };
    vn_encode_vkGetBufferMemoryRequirements(&enc, VK_COMMAND_GENERATE_REPLY_BIT_EXT, (VkDevice)H(ids->device), (VkBuffer)H(ids->buffer), &reqs);
    end(w, &enc);
}

uint32_t wire_buffer_types_reply(const void *reply, size_t size)
{
    struct vn_cs_decoder dec = { .cur = reply, .end = (const uint8_t *)reply + size };
    VkMemoryRequirements reqs = { 0 };
    vn_decode_vkGetBufferMemoryRequirements_reply(&dec, VK_NULL_HANDLE, VK_NULL_HANDLE, &reqs);
    return dec.fatal ? 0 : reqs.memoryTypeBits;
}

void wire_window_image(struct wire *w, const struct wire_ids *ids, uint64_t id, uint32_t format, uint32_t width, uint32_t height)
{
    struct vn_cs_encoder enc = begin(w);
    const uint64_t linear = 0;
    const VkExternalMemoryImageCreateInfo external = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
                                                       .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
    const VkImageDrmFormatModifierListCreateInfoEXT list = { .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT, .pNext = &external,
                                                             .drmFormatModifierCount = 1, .pDrmFormatModifiers = &linear };
    const VkImageCreateInfo info = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &list, .flags = VK_IMAGE_CREATE_ALIAS_BIT,
                                     .imageType = VK_IMAGE_TYPE_2D, .format = (VkFormat)format, .extent = { width, height, 1 }, .mipLevels = 1, .arrayLayers = 1,
                                     .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
                                     .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VkImage image = (VkImage)H(id);
    vn_encode_vkCreateImage(&enc, 0, (VkDevice)H(ids->device), &info, NULL, &image);
    end(w, &enc);
}

void wire_window_memory(struct wire *w, const struct wire_ids *ids, uint64_t id, uint64_t memory, uint32_t res_id, uint64_t size, uint32_t type)
{
    struct vn_cs_encoder enc = begin(w);
    const VkMemoryDedicatedAllocateInfo dedicated = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = (VkImage)H(id) };
    const VkImportMemoryResourceInfoMESA import = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_RESOURCE_INFO_MESA, .pNext = &dedicated, .resourceId = res_id };
    const VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import, .allocationSize = size, .memoryTypeIndex = type };
    VkDeviceMemory object = (VkDeviceMemory)H(memory);
    vn_encode_vkAllocateMemory(&enc, 0, (VkDevice)H(ids->device), &mai, NULL, &object);
    vn_encode_vkBindImageMemory(&enc, 0, (VkDevice)H(ids->device), (VkImage)H(id), object, 0);
    end(w, &enc);
}

void wire_destroy_image(struct wire *w, const struct wire_ids *ids, uint64_t id)
{
    struct vn_cs_encoder enc = begin(w);
    vn_encode_vkDestroyImage(&enc, 0, (VkDevice)H(ids->device), (VkImage)H(id), NULL);
    end(w, &enc);
}

void wire_image_size_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size)
{
    struct vn_cs_encoder enc = begin(w);
    reply_to(&enc, res_id, size);
    VkMemoryRequirements reqs = { 0 };
    vn_encode_vkGetImageMemoryRequirements(&enc, VK_COMMAND_GENERATE_REPLY_BIT_EXT, (VkDevice)H(ids->device), (VkImage)H(ids->guest_buffer), &reqs);
    end(w, &enc);
}

uint64_t wire_image_size_reply(const void *reply, size_t size)
{
    struct vn_cs_decoder dec = { .cur = reply, .end = (const uint8_t *)reply + size };
    VkMemoryRequirements reqs = { 0 };
    vn_decode_vkGetImageMemoryRequirements_reply(&dec, VK_NULL_HANDLE, VK_NULL_HANDLE, &reqs);
    return dec.fatal ? 0 : reqs.size;
}

void wire_image_layout_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size)
{
    struct vn_cs_encoder enc = begin(w);
    reply_to(&enc, res_id, size);
    const VkImageSubresource plane = { .aspectMask = VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT };
    VkSubresourceLayout layout = { 0 };
    vn_encode_vkGetImageSubresourceLayout(&enc, VK_COMMAND_GENERATE_REPLY_BIT_EXT, (VkDevice)H(ids->device), (VkImage)H(ids->guest_buffer), &plane, &layout);
    end(w, &enc);
}

uint64_t wire_image_layout_reply(const void *reply, size_t size, uint64_t *offset, uint64_t *bytes)
{
    struct vn_cs_decoder dec = { .cur = reply, .end = (const uint8_t *)reply + size };
    VkSubresourceLayout layout = { 0 };
    vn_decode_vkGetImageSubresourceLayout_reply(&dec, VK_NULL_HANDLE, VK_NULL_HANDLE, NULL, &layout);
    *offset = layout.offset;
    *bytes = layout.size;
    return dec.fatal ? 0 : layout.rowPitch;
}

void wire_allocate(struct wire *w, const struct wire_ids *ids, uint64_t id, uint64_t size, uint32_t type)
{
    struct vn_cs_encoder enc = begin(w);
    const VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = size, .memoryTypeIndex = type };
    VkDeviceMemory memory = (VkDeviceMemory)H(id);
    vn_encode_vkAllocateMemory(&enc, 0, (VkDevice)H(ids->device), &mai, NULL, &memory);
    end(w, &enc);
}

void wire_free_memory(struct wire *w, const struct wire_ids *ids, uint64_t id)
{
    struct vn_cs_encoder enc = begin(w);
    vn_encode_vkFreeMemory(&enc, 0, (VkDevice)H(ids->device), (VkDeviceMemory)H(id), NULL);
    end(w, &enc);
}

void wire_shared_image(struct wire *w, const struct wire_ids *ids, uint64_t id, uint32_t format, uint32_t width, uint32_t height, uint64_t pitch)
{
    struct vn_cs_encoder enc = begin(w);
    const uint64_t linear = 0;
    const VkSubresourceLayout plane = { .rowPitch = pitch };
    const VkExternalMemoryImageCreateInfo external = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
                                                       .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
    const VkImageDrmFormatModifierListCreateInfoEXT list = { .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT, .pNext = &external,
                                                             .drmFormatModifierCount = 1, .pDrmFormatModifiers = &linear };
    const VkImageDrmFormatModifierExplicitCreateInfoEXT rows = { .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT, .pNext = &external,
                                                                 .drmFormatModifier = linear, .drmFormatModifierPlaneCount = 1, .pPlaneLayouts = &plane };
    const VkImageCreateInfo info = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = pitch ? (const void *)&rows : &list,
                                     .imageType = VK_IMAGE_TYPE_2D, .format = (VkFormat)format, .extent = { width, height, 1 }, .mipLevels = 1, .arrayLayers = 1,
                                     .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
                                     .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                     .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VkImage image = (VkImage)H(id);
    vn_encode_vkCreateImage(&enc, 0, (VkDevice)H(ids->device), &info, NULL, &image);
    end(w, &enc);
}

void wire_pages_buffer(struct wire *w, const struct wire_ids *ids, uint64_t id, uint64_t memory, uint32_t res_id, uint64_t size, uint32_t type)
{
    struct vn_cs_encoder enc = begin(w);
    const VkDevice device = (VkDevice)H(ids->device);
    const VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                                     .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VkBuffer buffer = (VkBuffer)H(id);
    vn_encode_vkCreateBuffer(&enc, 0, device, &bci, NULL, &buffer);
    const VkImportMemoryResourceInfoMESA import = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_RESOURCE_INFO_MESA, .resourceId = res_id };
    const VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import, .allocationSize = size, .memoryTypeIndex = type };
    VkDeviceMemory object = (VkDeviceMemory)H(memory);
    vn_encode_vkAllocateMemory(&enc, 0, device, &mai, NULL, &object);
    vn_encode_vkBindBufferMemory(&enc, 0, device, buffer, object, 0);
    end(w, &enc);
}

void wire_copy_image(struct wire *w, const struct wire_ids *ids, uint64_t image, uint64_t buffer, uint32_t width, uint32_t height, int to_image, int first)
{
    struct vn_cs_encoder enc = begin(w);
    const VkDevice device = (VkDevice)H(ids->device);
    const VkCommandBuffer cb = (VkCommandBuffer)H(ids->cb[1]);
    const VkImage object = (VkImage)H(image);
    const VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    vn_encode_vkBeginCommandBuffer(&enc, 0, cb, &bi);
    const VkImageSubresourceRange whole = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1 };
    const VkImageMemoryBarrier take = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                                        .oldLayout = first ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                        .srcQueueFamilyIndex = first ? VK_QUEUE_FAMILY_IGNORED : VK_QUEUE_FAMILY_FOREIGN_EXT,
                                        .dstQueueFamilyIndex = first ? VK_QUEUE_FAMILY_IGNORED : 0, .image = object, .subresourceRange = whole };
    vn_encode_vkCmdPipelineBarrier(&enc, 0, cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &take);
    const VkBufferImageCopy region = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { width, height, 1 } };
    if (to_image) vn_encode_vkCmdCopyBufferToImage(&enc, 0, cb, (VkBuffer)H(buffer), object, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    else vn_encode_vkCmdCopyImageToBuffer(&enc, 0, cb, object, VK_IMAGE_LAYOUT_GENERAL, (VkBuffer)H(buffer), 1, &region);
    const VkImageMemoryBarrier give = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                                        .oldLayout = VK_IMAGE_LAYOUT_GENERAL, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                        .srcQueueFamilyIndex = 0, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT, .image = object, .subresourceRange = whole };
    vn_encode_vkCmdPipelineBarrier(&enc, 0, cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &give);
    vn_encode_vkEndCommandBuffer(&enc, 0, cb);
    const VkFence fence = (VkFence)H(ids->fence);
    vn_encode_vkResetFences(&enc, 0, device, 1, &fence);
    const VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    vn_encode_vkQueueSubmit(&enc, 0, (VkQueue)H(ids->queue), 1, &si, fence);
    vn_encode_vkWaitForFences(&enc, 0, device, 1, &fence, VK_TRUE, UINT64_MAX);
    end(w, &enc);
}

void wire_destroy_buffer(struct wire *w, const struct wire_ids *ids, uint64_t id)
{
    struct vn_cs_encoder enc = begin(w);
    vn_encode_vkDestroyBuffer(&enc, 0, (VkDevice)H(ids->device), (VkBuffer)H(id), NULL);
    end(w, &enc);
}

void wire_teardown(struct wire *w, const struct wire_ids *ids)
{
    struct vn_cs_encoder enc = begin(w);
    const VkDevice device = (VkDevice)H(ids->device);
    vn_encode_vkDestroyFence(&enc, 0, device, (VkFence)H(ids->fence), NULL);
    vn_encode_vkDestroyPipeline(&enc, 0, device, (VkPipeline)H(ids->pipeline), NULL);
    vn_encode_vkDestroyPipelineLayout(&enc, 0, device, (VkPipelineLayout)H(ids->playout), NULL);
    vn_encode_vkDestroyShaderModule(&enc, 0, device, (VkShaderModule)H(ids->shader), NULL);
    vn_encode_vkDestroyDescriptorPool(&enc, 0, device, (VkDescriptorPool)H(ids->dpool), NULL);
    vn_encode_vkDestroyDescriptorSetLayout(&enc, 0, device, (VkDescriptorSetLayout)H(ids->dsl), NULL);
    vn_encode_vkDestroyBuffer(&enc, 0, device, (VkBuffer)H(ids->buffer), NULL);
    vn_encode_vkFreeMemory(&enc, 0, device, (VkDeviceMemory)H(ids->memory), NULL);
    vn_encode_vkDestroyCommandPool(&enc, 0, device, (VkCommandPool)H(ids->pool), NULL);
    vn_encode_vkDestroyDevice(&enc, 0, device, NULL);
    vn_encode_vkDestroyInstance(&enc, 0, (VkInstance)H(ids->instance), NULL);
    end(w, &enc);
}
