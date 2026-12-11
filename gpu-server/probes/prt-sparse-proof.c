/* SPDX-License-Identifier: MIT
 * Guest-side Vulkan sparse residency proof. Run it in the Linux guest after
 * installing the matching Venus/RADV build; never from the PS5 host. A wrong
 * AMM PRT mapping can fault the GPU, so use a bounded guest process timeout.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#define ps5log(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
#include "prt-sparse-proof-check.h"
#include "prt-sparse-proof-spv.h"
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define DEADLINE_NS UINT64_C(10000000000)
#define VK_FNS(X) \
    X(CreateInstance) X(DestroyInstance) X(EnumeratePhysicalDevices) \
    X(GetPhysicalDeviceFeatures) X(GetPhysicalDeviceProperties) \
    X(GetPhysicalDeviceMemoryProperties) X(GetPhysicalDeviceQueueFamilyProperties) \
    X(CreateDevice) X(DestroyDevice) X(GetDeviceProcAddr) X(GetDeviceQueue) \
    X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(GetImageSparseMemoryRequirements) \
    X(AllocateMemory) X(FreeMemory) X(QueueBindSparse) X(CreateBuffer) X(DestroyBuffer) \
    X(GetBufferMemoryRequirements) X(BindBufferMemory) X(MapMemory) X(UnmapMemory) \
    X(FlushMappedMemoryRanges) X(InvalidateMappedMemoryRanges) \
    X(CreateImageView) X(DestroyImageView) X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) \
    X(CreateDescriptorPool) X(DestroyDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) \
    X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateShaderModule) X(DestroyShaderModule) \
    X(CreateComputePipelines) X(DestroyPipeline) X(CreateCommandPool) X(DestroyCommandPool) \
    X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdPipelineBarrier) \
    X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdPushConstants) X(CmdDispatch) X(QueueSubmit) \
    X(CreateFence) X(ResetFences) X(WaitForFences) X(DestroyFence)
#define DECLARE(name) PFN_vk##name name;
struct proof_vk { VK_FNS(DECLARE) };
#undef DECLARE

static uint32_t
memory_type(const VkPhysicalDeviceMemoryProperties *properties, uint32_t bits, VkMemoryPropertyFlags flags)
{
    for (uint32_t i = 0; i < properties->memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (properties->memoryTypes[i].propertyFlags & flags) == flags)
            return i;
    return UINT32_MAX;
}

static void
log_observation(bool ran, const struct ps5_prt_observation *v)
{
    ps5log("PRT PROOF %s run=%u unbound=(code=%08x resident=%u value=%08x) "
           "after-store=(code=%08x resident=%u value=%08x) "
           "bound=(code=%08x resident=%u value=%08x) "
           "roundtrip=(code=%08x resident=%u value=%08x)",
           ps5_prt_proof_pass(ran, v) ? "PASS" : "STOP", ran,
           v->unbound_code, v->unbound_resident, v->unbound_value,
           v->after_store_code, v->after_store_resident, v->after_store_value,
           v->bound_code, v->bound_resident, v->bound_value,
           v->bound_roundtrip_code, v->bound_roundtrip_resident, v->bound_roundtrip_value);
}

static int
prove_gpu(PFN_vkGetInstanceProcAddr get, struct ps5_prt_observation *observed, bool *ran)
{
    struct proof_vk f = {0};
    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory image_memory = VK_NULL_HANDLE, output_memory = VK_NULL_HANDLE;
    VkBuffer output = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
    VkShaderModule shader = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkCommandPool command_pool = VK_NULL_HANDLE;
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkExtent3D granularity = {0};
    bool image_bound = false, gpu_pending = false;
    void *mapped = NULL;
    int status = EIO;
    f.CreateInstance = (PFN_vkCreateInstance)get(VK_NULL_HANDLE, "vkCreateInstance");
    if (!f.CreateInstance) return ENOSYS;
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .apiVersion = VK_API_VERSION_1_1, .pApplicationName = "ps5wl-prt-sparse-proof"};
    const VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
#define TRY(expr) do { VkResult r = (expr); if (r != VK_SUCCESS) { ps5log("STOP %s result=%d", #expr, r); goto done; } } while (0)
    TRY(f.CreateInstance(&ici, NULL, &instance));
#define LOAD(name) f.name = (PFN_vk##name)get(instance, "vk" #name);
    VK_FNS(LOAD)
#undef LOAD
    if (!f.EnumeratePhysicalDevices || !f.GetPhysicalDeviceFeatures || !f.GetPhysicalDeviceProperties ||
        !f.GetPhysicalDeviceMemoryProperties || !f.GetPhysicalDeviceQueueFamilyProperties ||
        !f.CreateDevice || !f.GetDeviceProcAddr || !f.DestroyInstance)
        goto done;
    VkPhysicalDevice physical = VK_NULL_HANDLE, devices[8];
    uint32_t count = 0;
    TRY(f.EnumeratePhysicalDevices(instance, &count, NULL));
    if (!count || count > 8) goto done;
    TRY(f.EnumeratePhysicalDevices(instance, &count, devices));
    VkPhysicalDeviceFeatures features;
    VkPhysicalDeviceProperties properties;
    for (uint32_t i = 0; i < count; ++i) {
        f.GetPhysicalDeviceProperties(devices[i], &properties);
        if (strncmp(properties.deviceName, "Virtio-GPU Venus (PlayStation 5",
                    sizeof("Virtio-GPU Venus (PlayStation 5") - 1) == 0) {
            physical = devices[i];
            break;
        }
    }
    if (!physical) {
        ps5log("STOP PS5 Venus device not found");
        goto done;
    }
    f.GetPhysicalDeviceFeatures(physical, &features);
    if (!features.sparseBinding || !features.sparseResidencyImage2D ||
        !features.shaderResourceResidency || !properties.sparseProperties.residencyNonResidentStrict) {
        ps5log("STOP guest sparse capabilities unavailable: binding=%u image2D=%u shader=%u strict=%u",
               features.sparseBinding, features.sparseResidencyImage2D,
               features.shaderResourceResidency, properties.sparseProperties.residencyNonResidentStrict);
        goto done;
    }
    uint32_t family_count = 8;
    VkQueueFamilyProperties families[8];
    f.GetPhysicalDeviceQueueFamilyProperties(physical, &family_count, families);
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < family_count && i < 8; ++i)
        if (families[i].queueCount &&
            (families[i].queueFlags & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_SPARSE_BINDING_BIT)) ==
            (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_SPARSE_BINDING_BIT)) {
            family = i;
            break;
        }
    if (family == UINT32_MAX) goto done;
    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const VkPhysicalDeviceFeatures enabled = {.sparseBinding = VK_TRUE,
        .sparseResidencyImage2D = VK_TRUE, .shaderResourceResidency = VK_TRUE};
    const VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci, .pEnabledFeatures = &enabled};
    TRY(f.CreateDevice(physical, &dci, NULL, &device));
#define LOAD_DEVICE(name) if (!f.name) f.name = (PFN_vk##name)f.GetDeviceProcAddr(device, "vk" #name);
    VK_FNS(LOAD_DEVICE)
#undef LOAD_DEVICE
#define REQUIRE(name) if (!f.name) { ps5log("STOP missing vk%s", #name); goto done; }
    VK_FNS(REQUIRE)
#undef REQUIRE
    f.GetDeviceQueue(device, family, 0, &queue);
    if (!queue) goto done;
    VkPhysicalDeviceMemoryProperties memory_properties;
    f.GetPhysicalDeviceMemoryProperties(physical, &memory_properties);
    const VkImageCreateInfo image_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT,
        .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R32_UINT, .extent = {1024, 1024, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_STORAGE_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    TRY(f.CreateImage(device, &image_info, NULL, &image));
    VkMemoryRequirements req;
    f.GetImageMemoryRequirements(device, image, &req);
    uint32_t sparse_count = 0;
    f.GetImageSparseMemoryRequirements(device, image, &sparse_count, NULL);
    if (!sparse_count || sparse_count > 8) goto done;
    VkSparseImageMemoryRequirements sparse[8];
    f.GetImageSparseMemoryRequirements(device, image, &sparse_count, sparse);
    const VkSparseImageMemoryRequirements *color = NULL;
    for (uint32_t i = 0; i < sparse_count; ++i)
        if (sparse[i].formatProperties.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) {
            color = &sparse[i];
            break;
        }
    if (!color || !color->imageMipTailFirstLod ||
        !color->formatProperties.imageGranularity.width ||
        !color->formatProperties.imageGranularity.height)
        goto done;
    granularity = color->formatProperties.imageGranularity;
    if (granularity.width >= image_info.extent.width && granularity.height >= image_info.extent.height)
        goto done;
    const uint32_t image_type = memory_type(&memory_properties, req.memoryTypeBits,
                                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (image_type == UINT32_MAX) goto done;
    const VkMemoryAllocateInfo image_ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size, .memoryTypeIndex = image_type};
    TRY(f.AllocateMemory(device, &image_ai, NULL, &image_memory));
    const VkSparseImageMemoryBind bind = {.subresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0},
        .offset = {0, 0, 0}, .extent = granularity, .memory = image_memory};
    const VkSparseImageMemoryBindInfo bind_info = {.image = image, .bindCount = 1, .pBinds = &bind};
    const VkBindSparseInfo sparse_info = {.sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO,
        .imageBindCount = 1, .pImageBinds = &bind_info};
    const VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    TRY(f.CreateFence(device, &fci, NULL, &fence));
    gpu_pending = true;
    TRY(f.QueueBindSparse(queue, 1, &sparse_info, fence));
    TRY(f.WaitForFences(device, 1, &fence, VK_TRUE, DEADLINE_NS));
    gpu_pending = false;
    image_bound = true;
    TRY(f.ResetFences(device, 1, &fence));
    const VkBufferCreateInfo buffer_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = sizeof(*observed), .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    TRY(f.CreateBuffer(device, &buffer_info, NULL, &output));
    f.GetBufferMemoryRequirements(device, output, &req);
    const uint32_t output_type = memory_type(&memory_properties, req.memoryTypeBits,
                                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (output_type == UINT32_MAX) goto done;
    const VkMemoryAllocateInfo output_ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size, .memoryTypeIndex = output_type};
    TRY(f.AllocateMemory(device, &output_ai, NULL, &output_memory));
    TRY(f.BindBufferMemory(device, output, output_memory, 0));
    TRY(f.MapMemory(device, output_memory, 0, VK_WHOLE_SIZE, 0, &mapped));
    memset(mapped, 0xff, sizeof(*observed));
    const VkMappedMemoryRange map_range = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
        .memory = output_memory, .offset = 0, .size = VK_WHOLE_SIZE};
    TRY(f.FlushMappedMemoryRanges(device, 1, &map_range));
    const VkImageViewCreateInfo view_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R32_UINT,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    TRY(f.CreateImageView(device, &view_info, NULL, &view));
    const VkDescriptorSetLayoutBinding bindings[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    const VkDescriptorSetLayoutCreateInfo layout_ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 2, .pBindings = bindings};
    TRY(f.CreateDescriptorSetLayout(device, &layout_ci, NULL, &layout));
    const VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    const VkDescriptorPoolCreateInfo pool_ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = sizes};
    TRY(f.CreateDescriptorPool(device, &pool_ci, NULL, &pool));
    const VkDescriptorSetAllocateInfo set_ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &layout};
    TRY(f.AllocateDescriptorSets(device, &set_ai, &set));
    const VkDescriptorImageInfo image_desc = {.imageView = view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorBufferInfo output_desc = {.buffer = output, .offset = 0, .range = sizeof(*observed)};
    const VkWriteDescriptorSet writes[2] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0,
         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &image_desc},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1,
         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &output_desc}};
    f.UpdateDescriptorSets(device, 2, writes, 0, NULL);
    const VkPushConstantRange push = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 4 * sizeof(int32_t)};
    const VkPipelineLayoutCreateInfo pipeline_layout_ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &push};
    TRY(f.CreatePipelineLayout(device, &pipeline_layout_ci, NULL, &pipeline_layout));
    const VkShaderModuleCreateInfo module_ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(radv_ps5_prt_probe_spv), .pCode = radv_ps5_prt_probe_spv};
    TRY(f.CreateShaderModule(device, &module_ci, NULL, &shader));
    const VkComputePipelineCreateInfo pipeline_ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader, .pName = "main"},
        .layout = pipeline_layout};
    TRY(f.CreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipeline_ci, NULL, &pipeline));
    const VkCommandPoolCreateInfo command_pool_ci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = family};
    TRY(f.CreateCommandPool(device, &command_pool_ci, NULL, &command_pool));
    const VkCommandBufferAllocateInfo command_ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = command_pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    TRY(f.AllocateCommandBuffers(device, &command_ai, &command));
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    TRY(f.BeginCommandBuffer(command, &begin));
    const VkImageMemoryBarrier transition = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    f.CmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 0, NULL, 0, NULL, 1, &transition);
    const int32_t coords[4] = {granularity.width < image_info.extent.width ? (int32_t)granularity.width : 0,
                               granularity.width < image_info.extent.width ? 0 : (int32_t)granularity.height, 0, 0};
    f.CmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    f.CmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout, 0, 1, &set, 0, NULL);
    f.CmdPushConstants(command, pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(coords), coords);
    f.CmdDispatch(command, 1, 1, 1);
    TRY(f.EndCommandBuffer(command));
    const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1, .pCommandBuffers = &command};
    gpu_pending = true;
    TRY(f.QueueSubmit(queue, 1, &submit, fence));
    TRY(f.WaitForFences(device, 1, &fence, VK_TRUE, DEADLINE_NS));
    gpu_pending = false;
    TRY(f.InvalidateMappedMemoryRanges(device, 1, &map_range));
    memcpy(observed, mapped, sizeof(*observed));
    *ran = true;
    status = ps5_prt_proof_pass(true, observed) ? 0 : EIO;
 done:
    /* A timed-out or lost submit has unknown GPU ownership. Never reclaim its
     * image/BO or virtual mappings; the bounded operator stops the process. */
    if (gpu_pending) return EBUSY;
    if (image_bound && f.ResetFences && f.QueueBindSparse) {
        VkSparseImageMemoryBind unbind = {.subresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0},
            .offset = {0, 0, 0}, .extent = granularity};
        VkSparseImageMemoryBindInfo unbind_info = {.image = image, .bindCount = 1, .pBinds = &unbind};
        VkBindSparseInfo unbind_sparse = {.sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO,
            .imageBindCount = 1, .pImageBinds = &unbind_info};
        if (f.ResetFences(device, 1, &fence) != VK_SUCCESS ||
            f.QueueBindSparse(queue, 1, &unbind_sparse, fence) != VK_SUCCESS ||
            f.WaitForFences(device, 1, &fence, VK_TRUE, DEADLINE_NS) != VK_SUCCESS)
            return EBUSY;
    }
    if (mapped) f.UnmapMemory(device, output_memory);
    if (command_pool) f.DestroyCommandPool(device, command_pool, NULL);
    if (pipeline) f.DestroyPipeline(device, pipeline, NULL);
    if (shader) f.DestroyShaderModule(device, shader, NULL);
    if (pipeline_layout) f.DestroyPipelineLayout(device, pipeline_layout, NULL);
    if (pool) f.DestroyDescriptorPool(device, pool, NULL);
    if (layout) f.DestroyDescriptorSetLayout(device, layout, NULL);
    if (view) f.DestroyImageView(device, view, NULL);
    if (output) f.DestroyBuffer(device, output, NULL);
    if (output_memory) f.FreeMemory(device, output_memory, NULL);
    if (image) f.DestroyImage(device, image, NULL);
    if (image_memory) f.FreeMemory(device, image_memory, NULL);
    if (fence) f.DestroyFence(device, fence, NULL);
    if (device) f.DestroyDevice(device, NULL);
    if (instance) f.DestroyInstance(instance, NULL);
    return status;
#undef TRY
}

int
main(void)
{
    struct ps5_prt_observation values;
    memset(&values, 0xff, sizeof(values));
    bool ran = false;
    void *library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        ps5log("STOP Vulkan loader: %s", dlerror());
        return 1;
    }
    PFN_vkGetInstanceProcAddr get = (PFN_vkGetInstanceProcAddr)dlsym(library, "vkGetInstanceProcAddr");
    if (!get) {
        ps5log("STOP Vulkan loader has no vkGetInstanceProcAddr");
        dlclose(library);
        return 1;
    }
    int result = prove_gpu(get, &values, &ran);
    log_observation(ran, &values);
    dlclose(library);
    return result ? 1 : 0;
}
