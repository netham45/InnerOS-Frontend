/* The guest side of tests/venus-descriptor-heap.c, with the Venus driver's own encoders (see venus-wire.h). */
#include "venus-heap-wire.h"

#include "vn_protocol_driver.h"

#include <stdlib.h>
#include <string.h>

#define H(id) ((uintptr_t)(id))
#define PUSH_BYTES 8u

static struct vn_cs_encoder begin(struct wire *w) { return (struct vn_cs_encoder){ .data = w->p, .len = w->n, .cap = w->cap }; }
static void end(struct wire *w, struct vn_cs_encoder *enc)
{
    w->p = enc->data;
    w->n = enc->len;
    w->cap = enc->cap;
}
static struct vn_cs_encoder begin_reply(struct wire *w, uint32_t res_id, size_t size)
{
    struct vn_cs_encoder enc = begin(w);
    const VkCommandStreamDescriptionMESA stream = { .resourceId = res_id, .offset = 0, .size = size };
    vn_encode_vkSetReplyCommandStreamMESA(&enc, 0, &stream);
    return enc;
}
static struct vn_cs_decoder reader(const void *reply, size_t size) { return (struct vn_cs_decoder){ .cur = reply, .end = (const uint8_t *)reply + size }; }

/* heap.comp: result.v[push.draw] = the 8 inputs[i].v as digits of base 3
 *   layout(set = 0, binding = 0) readonly buffer In { uint v; } inputs[8];
 *   layout(set = 0, binding = 8) buffer Out { uint v[]; } result;
 *   layout(push_constant) uniform Push { uint first; uint draw; } push; */
static const uint32_t spirv[] = {
    0x07230203,0x00010300,0x0008000b,0x00000036,0x00000000,0x00020011,0x00000001,0x0006000b,
    0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
    0x0005000f,0x00000005,0x00000004,0x6e69616d,0x00000000,0x00060010,0x00000004,0x00000011,
    0x00000001,0x00000001,0x00000001,0x00030003,0x00000002,0x000001c2,0x00040005,0x00000004,
    0x6e69616d,0x00000000,0x00030005,0x00000017,0x00006e49,0x00040006,0x00000017,0x00000000,
    0x00000076,0x00040005,0x0000001a,0x75706e69,0x00007374,0x00030005,0x00000026,0x0074754f,
    0x00040006,0x00000026,0x00000000,0x00000076,0x00040005,0x00000028,0x75736572,0x0000746c,
    0x00040005,0x00000029,0x68737550,0x00000000,0x00050006,0x00000029,0x00000000,0x73726966,
    0x00000074,0x00050006,0x00000029,0x00000001,0x77617264,0x00000000,0x00040005,0x0000002b,
    0x68737570,0x00000000,0x00030047,0x00000017,0x00000002,0x00040048,0x00000017,0x00000000,
    0x00000018,0x00050048,0x00000017,0x00000000,0x00000023,0x00000000,0x00030047,0x0000001a,
    0x00000018,0x00040047,0x0000001a,0x00000021,0x00000000,0x00040047,0x0000001a,0x00000022,
    0x00000000,0x00040047,0x00000025,0x00000006,0x00000004,0x00030047,0x00000026,0x00000002,
    0x00050048,0x00000026,0x00000000,0x00000023,0x00000000,0x00040047,0x00000028,0x00000021,
    0x00000008,0x00040047,0x00000028,0x00000022,0x00000000,0x00030047,0x00000029,0x00000002,
    0x00050048,0x00000029,0x00000000,0x00000023,0x00000000,0x00050048,0x00000029,0x00000001,
    0x00000023,0x00000004,0x00040047,0x00000033,0x0000000b,0x00000019,0x00020013,0x00000002,
    0x00030021,0x00000003,0x00000002,0x00040015,0x00000006,0x00000020,0x00000000,0x0004002b,
    0x00000006,0x00000009,0x00000000,0x0004002b,0x00000006,0x00000011,0x00000008,0x00020014,
    0x00000012,0x0004002b,0x00000006,0x00000015,0x00000003,0x0003001e,0x00000017,0x00000006,
    0x0004001c,0x00000018,0x00000017,0x00000011,0x00040020,0x00000019,0x0000000c,0x00000018,
    0x0004003b,0x00000019,0x0000001a,0x0000000c,0x00040015,0x0000001c,0x00000020,0x00000001,
    0x0004002b,0x0000001c,0x0000001d,0x00000000,0x00040020,0x0000001e,0x0000000c,0x00000006,
    0x0004002b,0x0000001c,0x00000023,0x00000001,0x0003001d,0x00000025,0x00000006,0x0003001e,
    0x00000026,0x00000025,0x00040020,0x00000027,0x0000000c,0x00000026,0x0004003b,0x00000027,
    0x00000028,0x0000000c,0x0004001e,0x00000029,0x00000006,0x00000006,0x00040020,0x0000002a,
    0x00000009,0x00000029,0x0004003b,0x0000002a,0x0000002b,0x00000009,0x00040020,0x0000002c,
    0x00000009,0x00000006,0x00040017,0x00000031,0x00000006,0x00000003,0x0004002b,0x00000006,
    0x00000032,0x00000001,0x0006002c,0x00000031,0x00000033,0x00000032,0x00000032,0x00000032,
    0x00050036,0x00000002,0x00000004,0x00000000,0x00000003,0x000200f8,0x00000005,0x000200f9,
    0x0000000b,0x000200f8,0x0000000b,0x000700f5,0x00000006,0x00000035,0x00000009,0x00000005,
    0x00000021,0x0000000c,0x000700f5,0x00000006,0x00000034,0x00000009,0x00000005,0x00000024,
    0x0000000c,0x000500b0,0x00000012,0x00000013,0x00000034,0x00000011,0x000400f6,0x0000000d,
    0x0000000c,0x00000000,0x000400fa,0x00000013,0x0000000c,0x0000000d,0x000200f8,0x0000000c,
    0x00050084,0x00000006,0x00000016,0x00000035,0x00000015,0x00060041,0x0000001e,0x0000001f,
    0x0000001a,0x00000034,0x0000001d,0x0004003d,0x00000006,0x00000020,0x0000001f,0x00050080,
    0x00000006,0x00000021,0x00000016,0x00000020,0x00050080,0x00000006,0x00000024,0x00000034,
    0x00000023,0x000200f9,0x0000000b,0x000200f8,0x0000000d,0x00050041,0x0000002c,0x0000002d,
    0x0000002b,0x00000023,0x0004003d,0x00000006,0x0000002e,0x0000002d,0x00060041,0x0000001e,
    0x00000030,0x00000028,0x0000001d,0x0000002e,0x0003003e,0x00000030,0x00000035,0x000100fd,
    0x00010038
};

void heap_wire_instance(struct wire *w, const struct wire_ids *ids)
{
    struct vn_cs_encoder enc = begin(w);
    const VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "venus-descriptor-heap", .apiVersion = VK_API_VERSION_1_3 };
    const VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance instance = (VkInstance)H(ids->instance);
    vn_encode_vkCreateInstance(&enc, 0, &ici, NULL, &instance);
    end(w, &enc);
}

void heap_wire_device(struct wire *w, const struct wire_ids *ids)
{
    struct vn_cs_encoder enc = begin(w);
    uint32_t count = 1;
    VkPhysicalDevice phys = (VkPhysicalDevice)H(ids->phys);
    vn_encode_vkEnumeratePhysicalDevices(&enc, 0, (VkInstance)H(ids->instance), &count, &phys);

    static const char *const extensions[] = { "VK_EXT_descriptor_heap", "VK_KHR_shader_untyped_pointers", "VK_KHR_maintenance5" };
    VkPhysicalDeviceDescriptorHeapFeaturesEXT heap = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT, .descriptorHeap = VK_TRUE };
    VkPhysicalDeviceMaintenance5Features m5 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES, .pNext = &heap, .maintenance5 = VK_TRUE };
    VkPhysicalDeviceBufferDeviceAddressFeatures address = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES, .pNext = &m5,
                                                            .bufferDeviceAddress = VK_TRUE };
    const VkPhysicalDeviceFeatures features = { .shaderStorageBufferArrayDynamicIndexing = VK_TRUE };
    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority };
    const VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &address, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
                                     .enabledExtensionCount = 3, .ppEnabledExtensionNames = extensions, .pEnabledFeatures = &features };
    VkDevice device = (VkDevice)H(ids->device);
    vn_encode_vkCreateDevice(&enc, 0, phys, &dci, NULL, &device);
    const VkDeviceQueueTimelineInfoMESA timeline = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_TIMELINE_INFO_MESA, .ringIdx = 1 };
    const VkDeviceQueueInfo2 qi = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2, .pNext = &timeline };
    VkQueue queue = (VkQueue)H(ids->queue);
    vn_encode_vkGetDeviceQueue2(&enc, 0, device, &qi, &queue);

    const VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
    VkCommandPool pool = (VkCommandPool)H(ids->pool);
    vn_encode_vkCreateCommandPool(&enc, 0, device, &pci, NULL, &pool);
    const VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                               .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2 };
    VkCommandBuffer cbs[2] = { (VkCommandBuffer)H(ids->cb[0]), (VkCommandBuffer)H(ids->cb[1]) };
    vn_encode_vkAllocateCommandBuffers(&enc, 0, device, &cbai, cbs);
    const VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence = (VkFence)H(ids->fence);
    vn_encode_vkCreateFence(&enc, 0, device, &fci, NULL, &fence);
    const VkShaderModuleCreateInfo smci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(spirv), .pCode = spirv };
    VkShaderModule shader = (VkShaderModule)H(ids->shader);
    vn_encode_vkCreateShaderModule(&enc, 0, device, &smci, NULL, &shader);
    end(w, &enc);
}

void heap_wire_extensions_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size)
{
    struct vn_cs_encoder enc = begin_reply(w, res_id, size);
    static VkExtensionProperties props[HEAP_WIRE_EXTENSIONS];
    uint32_t count = HEAP_WIRE_EXTENSIONS;
    vn_encode_vkEnumerateDeviceExtensionProperties(&enc, VK_COMMAND_GENERATE_REPLY_BIT_EXT, (VkPhysicalDevice)H(ids->phys), NULL, &count, props);
    end(w, &enc);
}

int heap_wire_extension(const void *reply, size_t size, const char *name)
{
    struct vn_cs_decoder dec = reader(reply, size);
    static VkExtensionProperties props[HEAP_WIRE_EXTENSIONS];
    uint32_t count = HEAP_WIRE_EXTENSIONS;
    if (vn_decode_vkEnumerateDeviceExtensionProperties_reply(&dec, VK_NULL_HANDLE, NULL, &count, props) != VK_SUCCESS || dec.fatal) return -1;
    for (uint32_t i = 0; i < count; i++)
        if (!strcmp(props[i].extensionName, name)) return 1;
    return 0;
}

void heap_wire_buffer(struct wire *w, const struct wire_ids *ids, uint64_t id, uint64_t bytes, int heap)
{
    struct vn_cs_encoder enc = begin(w);
    const VkBufferUsageFlags2CreateInfo usage = { .sType = VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO,
        .usage = VK_BUFFER_USAGE_2_SHADER_DEVICE_ADDRESS_BIT | (heap ? VK_BUFFER_USAGE_2_DESCRIPTOR_HEAP_BIT_EXT : VK_BUFFER_USAGE_2_STORAGE_BUFFER_BIT) };
    const VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &usage, .size = bytes, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VkBuffer buffer = (VkBuffer)H(id);
    vn_encode_vkCreateBuffer(&enc, 0, (VkDevice)H(ids->device), &bci, NULL, &buffer);
    end(w, &enc);
}

void heap_wire_types_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size, uint64_t buffer)
{
    struct vn_cs_encoder enc = begin_reply(w, res_id, size);
    VkMemoryRequirements reqs = { 0 };
    vn_encode_vkGetBufferMemoryRequirements(&enc, VK_COMMAND_GENERATE_REPLY_BIT_EXT, (VkDevice)H(ids->device), (VkBuffer)H(buffer), &reqs);
    end(w, &enc);
}

void heap_wire_memory(struct wire *w, const struct wire_ids *ids, uint64_t buffer, uint64_t memory, uint32_t pages, uint64_t bytes, uint32_t type)
{
    struct vn_cs_encoder enc = begin(w);
    const VkDevice device = (VkDevice)H(ids->device);
    const VkMemoryAllocateFlagsInfo flags = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT };
    const VkImportMemoryResourceInfoMESA import = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_RESOURCE_INFO_MESA, .pNext = &flags, .resourceId = pages };
    const VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import, .allocationSize = bytes, .memoryTypeIndex = type };
    VkDeviceMemory object = (VkDeviceMemory)H(memory);
    vn_encode_vkAllocateMemory(&enc, 0, device, &mai, NULL, &object);
    vn_encode_vkBindBufferMemory(&enc, 0, device, (VkBuffer)H(buffer), object, 0);
    end(w, &enc);
}

void heap_wire_address_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size, uint64_t buffer)
{
    struct vn_cs_encoder enc = begin_reply(w, res_id, size);
    const VkBufferDeviceAddressInfo info = { .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = (VkBuffer)H(buffer) };
    vn_encode_vkGetBufferDeviceAddress(&enc, VK_COMMAND_GENERATE_REPLY_BIT_EXT, (VkDevice)H(ids->device), &info);
    end(w, &enc);
}

uint64_t heap_wire_address_reply(const void *reply, size_t size)
{
    struct vn_cs_decoder dec = reader(reply, size);
    const uint64_t address = vn_decode_vkGetBufferDeviceAddress_reply(&dec, VK_NULL_HANDLE, NULL);
    return dec.fatal ? 0 : address;
}

void heap_wire_size_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size)
{
    struct vn_cs_encoder enc = begin_reply(w, res_id, size);
    vn_encode_vkGetPhysicalDeviceDescriptorSizeEXT(&enc, VK_COMMAND_GENERATE_REPLY_BIT_EXT, (VkPhysicalDevice)H(ids->phys), VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    end(w, &enc);
}

uint64_t heap_wire_size_reply(const void *reply, size_t size)
{
    struct vn_cs_decoder dec = reader(reply, size);
    const uint64_t bytes = vn_decode_vkGetPhysicalDeviceDescriptorSizeEXT_reply(&dec, VK_NULL_HANDLE, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    return dec.fatal ? 0 : bytes;
}

void heap_wire_descriptor_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size, uint64_t address, uint64_t range, size_t bytes)
{
    struct vn_cs_encoder enc = begin_reply(w, res_id, size);
    const VkDeviceAddressRangeEXT at = { .address = address, .size = range };
    const VkResourceDescriptorInfoEXT info = { .sType = VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT, .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                               .data.pAddressRange = &at };
    uint8_t room[256];
    vn_encode_vkWriteResourceDescriptorMESA(&enc, VK_COMMAND_GENERATE_REPLY_BIT_EXT, (VkDevice)H(ids->device), &info, bytes, room);
    end(w, &enc);
}

int heap_wire_descriptor_reply(const void *reply, size_t size, void *descriptor, size_t bytes)
{
    struct vn_cs_decoder dec = reader(reply, size);
    return vn_decode_vkWriteResourceDescriptorMESA_reply(&dec, VK_NULL_HANDLE, NULL, bytes, descriptor) == VK_SUCCESS && !dec.fatal;
}

void heap_wire_pipelines(struct wire *w, const struct wire_ids *ids, uint64_t heap_pipeline, uint32_t stride, uint32_t sets)
{
    struct vn_cs_encoder enc = begin(w);
    const VkDevice device = (VkDevice)H(ids->device);
    VkComputePipelineCreateInfo cpci = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .basePipelineIndex = -1,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = (VkShaderModule)H(ids->shader), .pName = "main" } };

    /* descriptor 0 of the heap is the output; the 8 inputs start at the descriptor push.first */
    /* and two samplers for bindings the shader does not have: a good one, and the one that ended the compositor when Steam prepared Borderlands 4's shaders
     * (RADV looks up each value, whether the shader reads the binding or not) */
    const VkSamplerCreateInfo good = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .borderColor = VK_BORDER_COLOR_INT_OPAQUE_WHITE };
    const VkSamplerCreateInfo wrong = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = 77, .minFilter = -1, .mipmapMode = 1000135005, .addressModeU = 5,
                                        .addressModeV = -2, .addressModeW = 1000135005, .compareEnable = VK_TRUE, .compareOp = 1000135005, .borderColor = 1000135005 };
    const VkDescriptorSetAndBindingMappingEXT mappings[4] = {
        { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT, .firstBinding = 0, .bindingCount = 1, .resourceMask = VK_SPIRV_RESOURCE_TYPE_ALL_EXT,
          .source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT,
          .sourceData.pushIndex = { .heapOffset = 0, .pushOffset = 0, .heapIndexStride = stride, .heapArrayStride = stride } },
        { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT, .firstBinding = 8, .bindingCount = 1, .resourceMask = VK_SPIRV_RESOURCE_TYPE_ALL_EXT,
          .source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT, .sourceData.constantOffset = { .heapOffset = 0, .heapArrayStride = stride } },
        { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT, .firstBinding = 9, .bindingCount = 1, .resourceMask = VK_SPIRV_RESOURCE_TYPE_SAMPLER_BIT_EXT,
          .source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT, .sourceData.constantOffset.pEmbeddedSampler = &good },
        { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT, .firstBinding = 10, .bindingCount = 1, .resourceMask = VK_SPIRV_RESOURCE_TYPE_SAMPLER_BIT_EXT,
          .source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT, .sourceData.constantOffset.pEmbeddedSampler = &wrong },
    };
    const VkShaderDescriptorSetAndBindingMappingInfoEXT mapping = { .sType = VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT,
                                                                    .mappingCount = 4, .pMappings = mappings };
    const VkPipelineCreateFlags2CreateInfo flags = { .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO, .flags = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT };
    cpci.pNext = &flags;
    cpci.stage.pNext = &mapping;
    VkPipeline pipeline = (VkPipeline)H(heap_pipeline);
    vn_encode_vkCreateComputePipelines(&enc, 0, device, VK_NULL_HANDLE, 1, &cpci, NULL, &pipeline);
    cpci.pNext = cpci.stage.pNext = NULL;
    /* RADV looks a pipeline's samplers up, lavapipe only one that is an object of its own: the same code of the driver, and the same crash */
    VkSampler sampler = (VkSampler)H(heap_pipeline + 0x4000);
    vn_encode_vkCreateSampler(&enc, 0, device, &wrong, NULL, &sampler);
    vn_encode_vkDestroySampler(&enc, 0, device, sampler, NULL);

    const VkDescriptorSetLayoutBinding bindings[2] = {
        { .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = HEAP_WIRE_INPUTS, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
        { .binding = 8, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
    };
    const VkDescriptorSetLayoutCreateInfo dslci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = bindings };
    VkDescriptorSetLayout dsl = (VkDescriptorSetLayout)H(ids->dsl);
    vn_encode_vkCreateDescriptorSetLayout(&enc, 0, device, &dslci, NULL, &dsl);
    const VkPushConstantRange push = { .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .size = PUSH_BYTES };
    const VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
                                              .pushConstantRangeCount = 1, .pPushConstantRanges = &push };
    VkPipelineLayout layout = (VkPipelineLayout)H(ids->playout);
    vn_encode_vkCreatePipelineLayout(&enc, 0, device, &plci, NULL, &layout);
    cpci.layout = layout;
    pipeline = (VkPipeline)H(ids->pipeline);
    vn_encode_vkCreateComputePipelines(&enc, 0, device, VK_NULL_HANDLE, 1, &cpci, NULL, &pipeline);

    const VkDescriptorPoolSize psize = { .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = sets * (HEAP_WIRE_INPUTS + 1) };
    const VkDescriptorPoolCreateInfo dpci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = sets, .poolSizeCount = 1, .pPoolSizes = &psize };
    VkDescriptorPool dpool = (VkDescriptorPool)H(ids->dpool);
    vn_encode_vkCreateDescriptorPool(&enc, 0, device, &dpci, NULL, &dpool);
    end(w, &enc);
}

void heap_wire_sets(struct wire *w, const struct wire_ids *ids, uint64_t first, uint32_t count, uint64_t buffer, uint64_t stride, int table)
{
    struct vn_cs_encoder enc = begin(w);
    const VkDevice device = (VkDevice)H(ids->device);
    const VkDescriptorSetLayout dsl = (VkDescriptorSetLayout)H(ids->dsl);
    for (uint32_t i = 0; i < count; i++) {
        const VkDescriptorSetAllocateInfo dsai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = (VkDescriptorPool)H(ids->dpool),
                                                   .descriptorSetCount = 1, .pSetLayouts = &dsl };
        VkDescriptorSet set = (VkDescriptorSet)H(first + i);
        vn_encode_vkAllocateDescriptorSets(&enc, 0, device, &dsai, &set);
        VkDescriptorBufferInfo inputs[HEAP_WIRE_INPUTS];
        for (uint32_t k = 0; k < HEAP_WIRE_INPUTS; k++)
            inputs[k] = (VkDescriptorBufferInfo){ .buffer = (VkBuffer)H(buffer), .offset = HEAP_WIRE_RESULTS + (i * HEAP_WIRE_INPUTS + k) * stride, .range = 4 };
        const VkDescriptorBufferInfo output = { .buffer = (VkBuffer)H(buffer), .offset = 0, .range = HEAP_WIRE_RESULTS };
        const VkWriteDescriptorSet write = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = table ? 0 : 8,
                                             .descriptorCount = table ? HEAP_WIRE_INPUTS : 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                             .pBufferInfo = table ? inputs : &output };
        vn_encode_vkUpdateDescriptorSets(&enc, 0, device, 1, &write, 0, NULL);
    }
    end(w, &enc);
}

static void frame_begin(struct vn_cs_encoder *enc, VkCommandBuffer cb)
{
    const VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vn_encode_vkBeginCommandBuffer(enc, 0, cb, &bi);
}

static void frame_end(struct vn_cs_encoder *enc, const struct wire_ids *ids, VkCommandBuffer cb)
{
    const VkMemoryBarrier host = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
    vn_encode_vkCmdPipelineBarrier(enc, 0, cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, NULL, 0, NULL);
    vn_encode_vkEndCommandBuffer(enc, 0, cb);
    const VkDevice device = (VkDevice)H(ids->device);
    const VkFence fence = (VkFence)H(ids->fence);
    vn_encode_vkResetFences(enc, 0, device, 1, &fence);
    const VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    vn_encode_vkQueueSubmit(enc, 0, (VkQueue)H(ids->queue), 1, &si, fence);
    vn_encode_vkWaitForFences(enc, 0, device, 1, &fence, VK_TRUE, UINT64_MAX);
}

void heap_wire_copy(struct wire *w, const struct wire_ids *ids, uint64_t table, uint64_t set, uint32_t slot, uint32_t input)
{
    struct vn_cs_encoder enc = begin(w);
    const VkCopyDescriptorSet copy = { .sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, .srcSet = (VkDescriptorSet)H(table + input / HEAP_WIRE_INPUTS),
                                       .srcArrayElement = input % HEAP_WIRE_INPUTS, .dstSet = (VkDescriptorSet)H(set), .dstArrayElement = slot, .descriptorCount = 1 };
    vn_encode_vkUpdateDescriptorSets(&enc, 0, (VkDevice)H(ids->device), 0, NULL, 1, &copy);
    end(w, &enc);
}

void heap_wire_frame_sets(struct wire *w, const struct wire_ids *ids, uint64_t first, uint32_t draws)
{
    struct vn_cs_encoder enc = begin(w);
    const VkCommandBuffer cb = (VkCommandBuffer)H(ids->cb[0]);
    const VkPipelineLayout layout = (VkPipelineLayout)H(ids->playout);
    frame_begin(&enc, cb);
    vn_encode_vkCmdBindPipeline(&enc, 0, cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipeline)H(ids->pipeline));
    for (uint32_t i = 0; i < draws; i++) {
        const VkDescriptorSet set = (VkDescriptorSet)H(first + i);
        const uint32_t push[2] = { 0, i };
        vn_encode_vkCmdBindDescriptorSets(&enc, 0, cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
        vn_encode_vkCmdPushConstants(&enc, 0, cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
        vn_encode_vkCmdDispatch(&enc, 0, cb, 1, 1, 1);
    }
    frame_end(&enc, ids, cb);
    end(w, &enc);
}

void heap_wire_frame_heap(struct wire *w, const struct wire_ids *ids, uint64_t pipeline, uint64_t address, uint64_t bytes, uint64_t reserved, uint32_t draws)
{
    struct vn_cs_encoder enc = begin(w);
    const VkCommandBuffer cb = (VkCommandBuffer)H(ids->cb[1]);
    frame_begin(&enc, cb);
    const VkBindHeapInfoEXT heap = { .sType = VK_STRUCTURE_TYPE_BIND_HEAP_INFO_EXT, .heapRange = { .address = address, .size = bytes },
                                     .reservedRangeOffset = bytes - reserved, .reservedRangeSize = reserved };
    vn_encode_vkCmdBindResourceHeapEXT(&enc, 0, cb, &heap);
    vn_encode_vkCmdBindPipeline(&enc, 0, cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipeline)H(pipeline));
    for (uint32_t i = 0; i < draws; i++) {
        const uint32_t push[2] = { 1 + i * HEAP_WIRE_INPUTS, i };
        const VkPushDataInfoEXT data = { .sType = VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT, .data = { .address = push, .size = sizeof(push) } };
        vn_encode_vkCmdPushDataEXT(&enc, 0, cb, &data);
        vn_encode_vkCmdDispatch(&enc, 0, cb, 1, 1, 1);
    }
    frame_end(&enc, ids, cb);
    end(w, &enc);
}

void heap_wire_kind_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t offset, size_t size, unsigned kind, uint64_t address, size_t bytes)
{
    struct vn_cs_encoder enc = begin(w);
    const VkCommandStreamDescriptionMESA stream = { .resourceId = res_id, .offset = offset, .size = size };
    vn_encode_vkSetReplyCommandStreamMESA(&enc, 0, &stream);
    uint8_t room[256];
    if (kind == HEAP_WIRE_SAMPLER) {
        const VkSamplerCreateInfo sampler = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .maxLod = 4.0f };
        vn_encode_vkWriteSamplerDescriptorMESA(&enc, VK_COMMAND_GENERATE_REPLY_BIT_EXT, (VkDevice)H(ids->device), &sampler, bytes, room);
        end(w, &enc);
        return;
    }
    const VkDeviceAddressRangeEXT at = { .address = address, .size = 256 };
    const VkTexelBufferDescriptorInfoEXT texels = { .sType = VK_STRUCTURE_TYPE_TEXEL_BUFFER_DESCRIPTOR_INFO_EXT, .format = VK_FORMAT_R32_UINT, .addressRange = at };
    VkResourceDescriptorInfoEXT info = { .sType = VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT, .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER };
    if (kind == HEAP_WIRE_TEXEL) {
        info.type = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
        info.data.pTexelBuffer = &texels;
    } else if (kind != HEAP_WIRE_NONE) {
        if (kind == HEAP_WIRE_UNIFORM) info.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        info.data.pAddressRange = &at;
    }
    vn_encode_vkWriteResourceDescriptorMESA(&enc, VK_COMMAND_GENERATE_REPLY_BIT_EXT, (VkDevice)H(ids->device), &info, bytes, room);
    end(w, &enc);
}
