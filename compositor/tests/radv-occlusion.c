/* SPDX-License-Identifier: MIT */
#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#include "radv-occlusion-frag.h"
#include "radv-occlusion-vert.h"

#ifdef PS5WL_PS5
#include <unistd.h>
#include "ps5.h"
#include "ps5log.h"
#endif

/* Exercise nonzero firstQuery, destination offsets and padded strides. Use
 * enough slots to cover an ordinary pool clear and more than one copy group. */
enum { SIDE = 64, FIRST = 3, COUNT = 129, POOL_SIZE = FIRST + COUNT + 3, FRAMES = 16,
       OFFSET64 = 32, STRIDE64 = 24, OFFSET32 = OFFSET64 + COUNT * STRIDE64 + 16,
       STRIDE32 = 12, BUFFER_SIZE = OFFSET32 + COUNT * STRIDE32 + 16, POISON = 0xa5 };

static void
report(const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
#ifdef PS5WL_PS5
    ps5log("radv-occlusion: %s", line);
#else
    fprintf(stderr, "radv-occlusion: %s\n", line);
#endif
}

static _Noreturn void
fail(const char *call, VkResult result)
{
    report("FAIL %s: VkResult=%d", call, result);
#ifdef PS5WL_PS5
    ps5log_flush_wait(1000);
#endif
    /* Do not wait for or destroy a device potentially stuck in a GPU wait. */
    _Exit(1);
}

#define VK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) fail(#call, r_); } while (0)

static VkDeviceMemory
allocate(VkDevice device, const VkPhysicalDeviceMemoryProperties *properties,
         VkMemoryRequirements req, VkMemoryPropertyFlags flags)
{
    for (uint32_t i = 0; i < properties->memoryTypeCount; ++i) {
        if (!(req.memoryTypeBits & (UINT32_C(1) << i)) ||
            (properties->memoryTypes[i].propertyFlags & flags) != flags)
            continue;
        const VkMemoryAllocateInfo info = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = req.size, .memoryTypeIndex = i };
        VkDeviceMemory memory;
        VK(vkAllocateMemory(device, &info, NULL, &memory));
        return memory;
    }
    fail("find memory type", VK_ERROR_FEATURE_NOT_PRESENT);
}

static VkShaderModule
shader(VkDevice device, size_t size, const uint32_t *words)
{
    VkShaderModule module;
    const VkShaderModuleCreateInfo info = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = size, .pCode = words };
    VK(vkCreateShaderModule(device, &info, NULL, &module));
    return module;
}

static VkPipeline
pipeline(VkDevice device, VkRenderPass pass, VkPipelineLayout layout)
{
    VkShaderModule vert = shader(device, sizeof(radv_occlusion_vert), radv_occlusion_vert);
    VkShaderModule frag = shader(device, sizeof(radv_occlusion_frag), radv_occlusion_frag);
    const VkPipelineShaderStageCreateInfo stages[] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .module = vert, .stage = VK_SHADER_STAGE_VERTEX_BIT, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .module = frag, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .pName = "main" },
    };
    const VkPipelineVertexInputStateCreateInfo vertex = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    const VkPipelineInputAssemblyStateCreateInfo assembly = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    const VkViewport vp = { .width = SIDE, .height = SIDE, .maxDepth = 1.0f };
    const VkRect2D scissor = { .extent = { SIDE, SIDE } };
    const VkPipelineViewportStateCreateInfo viewport = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &scissor };
    const VkPipelineRasterizationStateCreateInfo raster = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1.0f };
    const VkPipelineMultisampleStateCreateInfo multisample = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    const VkPipelineDepthStencilStateCreateInfo depth = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = VK_TRUE, .depthCompareOp = VK_COMPARE_OP_LESS };
    const VkGraphicsPipelineCreateInfo info = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vertex, .pInputAssemblyState = &assembly,
        .pViewportState = &viewport, .pRasterizationState = &raster, .pMultisampleState = &multisample,
        .pDepthStencilState = &depth, .layout = layout, .renderPass = pass };
    VkPipeline result;
    VK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, NULL, &result));
    vkDestroyShaderModule(device, frag, NULL);
    vkDestroyShaderModule(device, vert, NULL);
    return result;
}

static void
submit(VkDevice device, VkQueue queue, const VkCommandBuffer *cmds, uint32_t count, VkFence fence)
{
    VK(vkEndCommandBuffer(cmds[count - 1]));
    const VkSubmitInfo info = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = count, .pCommandBuffers = cmds };
    VK(vkResetFences(device, 1, &fence));
    VK(vkQueueSubmit(queue, 1, &info, fence));
    VK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_C(3000000000)));
}

static void
begin(VkCommandBuffer cmd)
{
    const VkCommandBufferBeginInfo info = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VK(vkBeginCommandBuffer(cmd, &info));
}

static int
validate(VkDevice device, VkQueryPool pool, const uint8_t *mapped, unsigned frame, VkBool32 precise)
{
    struct result64 { uint64_t samples, avail; } host64[COUNT];
    struct result32 { uint32_t samples, avail; } host32[COUNT];
    memset(host64, POISON, sizeof(host64));
    memset(host32, POISON, sizeof(host32));
    const VkQueryResultFlags flags = VK_QUERY_RESULT_WITH_AVAILABILITY_BIT;
    /* A waited fence makes both paths available; do not let a second wait
     * conceal a missing publication from the first copy. */
    const VkResult r64 = vkGetQueryPoolResults(device, pool, FIRST, COUNT, sizeof(host64), host64, sizeof(*host64),
                                             flags | VK_QUERY_RESULT_64_BIT);
    const VkResult r32 = vkGetQueryPoolResults(device, pool, FIRST, COUNT, sizeof(host32), host32, sizeof(*host32), flags);
    if (r64 != VK_SUCCESS || r32 != VK_SUCCESS) {
        report("FAIL frame=%u host result64=%d result32=%d", frame, r64, r32);
        return 1;
    }

    uint8_t expected[BUFFER_SIZE];
    memset(expected, POISON, sizeof(expected));
    for (unsigned q = 0; q < COUNT; q++) {
        const unsigned visible = (q + frame) & 1;
        struct result64 gpu64;
        struct result32 gpu32;
        memcpy(&gpu64, mapped + OFFSET64 + q * STRIDE64, sizeof(gpu64));
        memcpy(&gpu32, mapped + OFFSET32 + q * STRIDE32, sizeof(gpu32));
        const uint64_t count = host64[q].samples;
        const uint64_t expected_samples = visible ? SIDE * SIDE : 0;
        if (!host64[q].avail || !host32[q].avail || !gpu64.avail || !gpu32.avail ||
            (count != 0) != visible || (precise && (q & 2) && count != expected_samples) ||
            host32[q].samples != count || gpu64.samples != count || gpu32.samples != count) {
            report("FAIL frame=%u query=%u visible=%u gpu64=%" PRIu64 "/%" PRIu64 " gpu32=%u/%u host64=%" PRIu64
                   "/%" PRIu64 " host32=%u/%u", frame, FIRST + q, visible, gpu64.samples, gpu64.avail,
                   gpu32.samples, gpu32.avail, count, host64[q].avail, host32[q].samples, host32[q].avail);
            return 1;
        }
        /* Vulkan only requires availability to be nonzero. Keep the obtained
         * value when checking every prefix, suffix and stride-padding byte. */
        memcpy(expected + OFFSET64 + q * STRIDE64, &gpu64, sizeof(gpu64));
        memcpy(expected + OFFSET32 + q * STRIDE32, &gpu32, sizeof(gpu32));
    }
    if (memcmp(mapped, expected, BUFFER_SIZE) != 0) {
        report("FAIL frame=%u copy overwrote destination padding", frame);
        return 1;
    }
    return 0;
}

int
main(void)
{
#ifdef PS5WL_PS5
    if (ps5log_init("ps5wl-radv-occlusion", 9651))
        return 1;
    struct ps5_app_info info = {0};
    const int app = sceSystemServiceGetAppIdOfRunningBigApp();
    if (app <= 0 || sceKernelGetAppInfo(getpid(), &info) || info.app_id != (uint32_t)app)
        fail("foreground title check", VK_ERROR_INITIALIZATION_FAILED);
    if (ps5log_wait_client(5000))
        fail("prearmed capture client", VK_ERROR_INITIALIZATION_FAILED);
#endif
    VkInstance instance;
    const VkApplicationInfo app_info = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "PS5 RADV occlusion regression", .apiVersion = VK_API_VERSION_1_1 };
    const VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app_info };
    VK(vkCreateInstance(&ici, NULL, &instance));
    VkPhysicalDevice physical;
    uint32_t devices = 1;
    const VkResult enumerate = vkEnumeratePhysicalDevices(instance, &devices, &physical);
    if (enumerate != VK_SUCCESS && enumerate != VK_INCOMPLETE)
        fail("enumerate physical devices", enumerate);
    if (!devices)
        fail("no physical device", VK_ERROR_INITIALIZATION_FAILED);
    VkPhysicalDeviceProperties props;
    VkPhysicalDeviceMemoryProperties memories;
    VkPhysicalDeviceFeatures features;
    vkGetPhysicalDeviceProperties(physical, &props);
    vkGetPhysicalDeviceMemoryProperties(physical, &memories);
    vkGetPhysicalDeviceFeatures(physical, &features);
    report("device=%s precise=%u", props.deviceName, features.occlusionQueryPrecise);

    uint32_t queue_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &queue_count, NULL);
    VkQueueFamilyProperties *queues = calloc(queue_count, sizeof(*queues));
    if (!queues)
        fail("queue family properties", VK_ERROR_OUT_OF_HOST_MEMORY);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &queue_count, queues);
    uint32_t family = 0;
    while (family < queue_count && !(queues[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
        family++;
    free(queues);
    if (family == queue_count)
        fail("graphics queue", VK_ERROR_FEATURE_NOT_PRESENT);
    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo queue_info = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority };
    const VkPhysicalDeviceFeatures enable = { .occlusionQueryPrecise = features.occlusionQueryPrecise };
    const VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info, .pEnabledFeatures = &enable };
    VkDevice device;
    VK(vkCreateDevice(physical, &dci, NULL, &device));
    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);

    const VkFormat format = VK_FORMAT_D32_SFLOAT;
    const VkImageCreateInfo image_info = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = format, .extent = { SIDE, SIDE, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT };
    VkImage image;
    VkMemoryRequirements req;
    VK(vkCreateImage(device, &image_info, NULL, &image));
    vkGetImageMemoryRequirements(device, image, &req);
    VkDeviceMemory image_memory = allocate(device, &memories, req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK(vkBindImageMemory(device, image, image_memory, 0));
    const VkImageViewCreateInfo view_info = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
        .subresourceRange = { .aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .levelCount = 1, .layerCount = 1 } };
    VkImageView view;
    VK(vkCreateImageView(device, &view_info, NULL, &view));

    const VkAttachmentDescription attachment = { .format = format, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    const VkAttachmentReference depth_ref = { .layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    const VkSubpassDescription subpass = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .pDepthStencilAttachment = &depth_ref };
    const VkRenderPassCreateInfo pass_info = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &subpass };
    VkRenderPass pass;
    VK(vkCreateRenderPass(device, &pass_info, NULL, &pass));
    const VkFramebufferCreateInfo fb_info = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = pass,
        .attachmentCount = 1, .pAttachments = &view, .width = SIDE, .height = SIDE, .layers = 1 };
    VkFramebuffer fb;
    VK(vkCreateFramebuffer(device, &fb_info, NULL, &fb));
    const VkPushConstantRange push = { .stageFlags = VK_SHADER_STAGE_VERTEX_BIT, .size = sizeof(float) };
    const VkPipelineLayoutCreateInfo layout_info = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &push };
    VkPipelineLayout layout;
    VK(vkCreatePipelineLayout(device, &layout_info, NULL, &layout));
    VkPipeline pipe = pipeline(device, pass, layout);

    const VkBufferCreateInfo buffer_info = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = BUFFER_SIZE, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    VkBuffer buffer;
    VK(vkCreateBuffer(device, &buffer_info, NULL, &buffer));
    vkGetBufferMemoryRequirements(device, buffer, &req);
    VkDeviceMemory buffer_memory = allocate(device, &memories, req,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK(vkBindBufferMemory(device, buffer, buffer_memory, 0));
    void *mapped;
    VK(vkMapMemory(device, buffer_memory, 0, VK_WHOLE_SIZE, 0, &mapped));

    const VkQueryPoolCreateInfo query_info = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = POOL_SIZE };
    VkQueryPool query_pool;
    VK(vkCreateQueryPool(device, &query_info, NULL, &query_pool));
    const VkCommandPoolCreateInfo pool_info = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family };
    VkCommandPool pool;
    VK(vkCreateCommandPool(device, &pool_info, NULL, &pool));
    const VkCommandBufferAllocateInfo cmd_info = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2 };
    VkCommandBuffer cmds[2];
    VK(vkAllocateCommandBuffers(device, &cmd_info, cmds));
    const VkFenceCreateInfo fence_info = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence;
    VK(vkCreateFence(device, &fence_info, NULL, &fence));

    int result = 0;
    const VkClearValue clear = { .depthStencil = { .depth = 0.25f } };
    const VkRenderPassBeginInfo rp = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = pass, .framebuffer = fb, .renderArea = { .extent = { SIDE, SIDE } },
        .clearValueCount = 1, .pClearValues = &clear };
    for (unsigned frame = 0; frame < FRAMES; frame++) {
        VK(vkResetCommandPool(device, pool, 0));
        VkCommandBuffer cmd = cmds[0];
        /* Check reset publication separately after an earlier nonzero frame. */
        if (frame == 1) {
            begin(cmd);
            vkCmdResetQueryPool(cmd, query_pool, FIRST, COUNT);
            submit(device, queue, cmds, 1, fence);
            uint64_t reset[] = { UINT64_MAX, UINT64_MAX };
            VkResult r = vkGetQueryPoolResults(device, query_pool, FIRST + 1, 1, sizeof(reset), reset, sizeof(reset),
                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
            if (r != VK_NOT_READY || reset[0] != UINT64_MAX || reset[1]) {
                report("FAIL reset result=%d samples=%" PRIu64 " avail=%" PRIu64, r, reset[0], reset[1]);
                result = 1;
                break;
            }
            VK(vkResetCommandPool(device, pool, 0));
        }
        memset(mapped, POISON, BUFFER_SIZE);
        begin(cmd);
        vkCmdResetQueryPool(cmd, query_pool, FIRST, COUNT);
        vkCmdBeginRenderPass(cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        for (unsigned q = 0; q < COUNT; q++) {
            const float z = ((q + frame) & 1) ? 0.125f : 0.75f;
            const VkQueryControlFlags flags = features.occlusionQueryPrecise && (q & 2) ? VK_QUERY_CONTROL_PRECISE_BIT : 0;
            vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(z), &z);
            vkCmdBeginQuery(cmd, query_pool, FIRST + q, flags);
            vkCmdDraw(cmd, 3, 1, 0, 0);
            vkCmdEndQuery(cmd, query_pool, FIRST + q);
        }
        vkCmdEndRenderPass(cmd);
        /* Alternate same-buffer copies and copies from the following command
         * buffer, as an application's render batch and Venus feedback do. */
        const uint32_t cmd_count = 1 + (frame & 1);
        if (cmd_count == 2) {
            VK(vkEndCommandBuffer(cmd));
            cmd = cmds[1];
            begin(cmd);
        }
        const VkQueryResultFlags wait = VK_QUERY_RESULT_WAIT_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT;
        vkCmdCopyQueryPoolResults(cmd, query_pool, FIRST, COUNT, buffer, OFFSET64, STRIDE64, wait | VK_QUERY_RESULT_64_BIT);
        vkCmdCopyQueryPoolResults(cmd, query_pool, FIRST, COUNT, buffer, OFFSET32, STRIDE32, wait);
        const VkBufferMemoryBarrier to_host = { .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = buffer, .size = VK_WHOLE_SIZE };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                             0, NULL, 1, &to_host, 0, NULL);
        submit(device, queue, cmds, cmd_count, fence);
        result = validate(device, query_pool, mapped, frame, features.occlusionQueryPrecise);
        if (result)
            break;
    }
    if (!result)
        report("PASS %u alternating queries, %u pool reuses, GPU and host 32/64-bit results agree", COUNT * FRAMES, FRAMES - 1);

    vkDestroyFence(device, fence, NULL);
    vkDestroyCommandPool(device, pool, NULL);
    vkDestroyQueryPool(device, query_pool, NULL);
    vkUnmapMemory(device, buffer_memory);
    vkDestroyBuffer(device, buffer, NULL);
    vkFreeMemory(device, buffer_memory, NULL);
    vkDestroyPipeline(device, pipe, NULL);
    vkDestroyPipelineLayout(device, layout, NULL);
    vkDestroyFramebuffer(device, fb, NULL);
    vkDestroyRenderPass(device, pass, NULL);
    vkDestroyImageView(device, view, NULL);
    vkDestroyImage(device, image, NULL);
    vkFreeMemory(device, image_memory, NULL);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
#ifdef PS5WL_PS5
    ps5log_flush_wait(1000);
#endif
    return result;
}
