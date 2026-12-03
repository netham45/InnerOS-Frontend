/* SPDX-License-Identifier: MIT */
/* Native PS5 proof only: two RADV devices, one opaque SHM image, no guest. */
#define _POSIX_C_SOURCE 200809L
#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "ps5.h"
#include "ps5log.h"

#define MEMORY_HANDLE VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT
#define SYNC_HANDLE VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT
#define FENCE_NS UINT64_C(3000000000)

enum { PIXEL_BYTES = 4, ROUNDS = 4 };

/* Older released ICDs still run the baseline oracle. */
extern bool ps5wl_radv_shared_map_charge(int, uint64_t, void (*)(uint64_t)) __attribute__((weak));
extern void *ps5wl_radv_shared_map_retain(int, uint64_t, const void **) __attribute__((weak));
extern void ps5wl_radv_shared_map_release(void *) __attribute__((weak));
static uint64_t released_charge;

static void
charge_released(uint64_t bytes)
{
    released_charge += bytes;
}

static const VkImageSubresourceRange color_range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
static const VkImageUsageFlags image_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

struct side {
    VkDevice device;
    VkQueue queue;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;
    VkSemaphore signal, wait;
    VkImage image;
    VkImageView view;
    VkDeviceMemory memory, read_memory;
    VkBuffer read_buffer;
    uint8_t *readback;
};

static void
report(const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    ps5log("venus-linear-alias: %s", line);
}

static _Noreturn void
fail(const char *stage, VkResult result)
{
    report("FAIL %s: VkResult=%d", stage, result);
    ps5log_flush_wait(1000);
    /* Pending submissions may not be safe to destroy; let the process exit. */
    ps5_process_exit(1);
}

#define VK(call) do { VkResult rc = (call); if (rc != VK_SUCCESS) fail(#call, rc); } while (0)
#define REQUIRE(cond, stage) do { if (!(cond)) fail(stage, VK_ERROR_INITIALIZATION_FAILED); } while (0)
#define DEVICE_PROC(device, name) \
    PFN_vk##name name = (PFN_vk##name) vkGetDeviceProcAddr(device, "vk" #name); \
    REQUIRE(name, "vk" #name)

static size_t
flexible_available(void)
{
    extern int sceKernelAvailableFlexibleMemorySize(size_t *);
    size_t bytes = 0;
    REQUIRE(sceKernelAvailableFlexibleMemorySize(&bytes) == 0, "flexible memory query");
    return bytes;
}

static uint32_t
memory_type(const VkPhysicalDeviceMemoryProperties *properties, uint32_t bits,
            VkMemoryPropertyFlags required)
{
    for (uint32_t i = 0; i < properties->memoryTypeCount; i++) {
        if ((bits & (UINT32_C(1) << i)) &&
            (properties->memoryTypes[i].propertyFlags & required) == required)
            return i;
    }
    fail("compatible host-visible memory type", VK_ERROR_FEATURE_NOT_PRESENT);
}

static void
make_side(struct side *s, VkPhysicalDevice physical, uint32_t family,
          const VkPhysicalDeviceMemoryProperties *properties, VkFormat format, VkExtent2D extent)
{
    static const char *const extensions[] = {
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
    };
    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority };
    const VkPhysicalDeviceVulkan13Features features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .dynamicRendering = VK_TRUE,
    };
    const VkDeviceCreateInfo di = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &features,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi, .enabledExtensionCount = 2,
        .ppEnabledExtensionNames = extensions };
    VK(vkCreateDevice(physical, &di, NULL, &s->device));
    vkGetDeviceQueue(s->device, family, 0, &s->queue);

    const VkExternalMemoryImageCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, .handleTypes = MEMORY_HANDLE,
    };
    const VkImageCreateInfo image = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &external,
        .flags = VK_IMAGE_CREATE_ALIAS_BIT, .imageType = VK_IMAGE_TYPE_2D, .format = format,
        .extent = { extent.width, extent.height, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_LINEAR, .usage = image_usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VK(vkCreateImage(s->device, &image, NULL, &s->image));

    const VkBufferCreateInfo buffer = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = (VkDeviceSize)extent.width * extent.height * PIXEL_BYTES,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VK(vkCreateBuffer(s->device, &buffer, NULL, &s->read_buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(s->device, s->read_buffer, &req);
    const VkMemoryAllocateInfo alloc = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size, .memoryTypeIndex = memory_type(properties, req.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    VK(vkAllocateMemory(s->device, &alloc, NULL, &s->read_memory));
    VK(vkBindBufferMemory(s->device, s->read_buffer, s->read_memory, 0));
    void *mapped;
    VK(vkMapMemory(s->device, s->read_memory, 0, VK_WHOLE_SIZE, 0, &mapped));
    s->readback = mapped;

    const VkCommandPoolCreateInfo pool = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = family };
    VK(vkCreateCommandPool(s->device, &pool, NULL, &s->pool));
    const VkCommandBufferAllocateInfo cmd = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = s->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VK(vkAllocateCommandBuffers(s->device, &cmd, &s->cmd));
    const VkFenceCreateInfo fence = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VK(vkCreateFence(s->device, &fence, NULL, &s->fence));
    const VkExportSemaphoreCreateInfo export = { .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
        .handleTypes = SYNC_HANDLE };
    VkSemaphoreCreateInfo semaphore = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &export };
    VK(vkCreateSemaphore(s->device, &semaphore, NULL, &s->signal));
    semaphore.pNext = NULL;
    VK(vkCreateSemaphore(s->device, &semaphore, NULL, &s->wait));
}

static void *
bind_aliases(struct side *a, struct side *b, const VkPhysicalDeviceMemoryProperties *properties,
             VkFormat format, VkExtent2D extent, const uint8_t **borrow, uint64_t *charge)
{
    VkMemoryRequirements ar, br;
    vkGetImageMemoryRequirements(a->device, a->image, &ar);
    vkGetImageMemoryRequirements(b->device, b->image, &br);
    REQUIRE(ar.size == br.size && ar.alignment == br.alignment, "identical image requirements");
    const uint32_t type = memory_type(properties, ar.memoryTypeBits & br.memoryTypeBits,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    const VkExportMemoryAllocateInfo export = { .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
        .handleTypes = MEMORY_HANDLE };
    VkMemoryDedicatedAllocateInfo dedicated = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .pNext = &export, .image = a->image };
    const VkMemoryAllocateInfo alloc = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &dedicated, .allocationSize = ar.size, .memoryTypeIndex = type };
    VK(vkAllocateMemory(a->device, &alloc, NULL, &a->memory));
    VK(vkBindImageMemory(a->device, a->image, a->memory, 0));
    report("flexible producer=%zu", flexible_available());

    DEVICE_PROC(a->device, GetMemoryFdKHR);
    const VkMemoryGetFdInfoKHR fd_info = { .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
        .memory = a->memory, .handleType = MEMORY_HANDLE };
    int fd;
    VK(GetMemoryFdKHR(a->device, &fd_info, &fd));
    struct stat st;
    REQUIRE(fstat(fd, &st) == 0 && st.st_size > 0 && (uint64_t)st.st_size >= ar.size,
            "opaque fd has full shared-memory extent");
    void *hold = NULL;
    const size_t producer_flex = flexible_available();
    if (ps5wl_radv_shared_map_charge && ps5wl_radv_shared_map_retain && ps5wl_radv_shared_map_release) {
        const void *address = NULL;
        *charge = ar.size;
        REQUIRE(ps5wl_radv_shared_map_charge(fd, *charge, charge_released), "charge the live mapping");
        REQUIRE(!ps5wl_radv_shared_map_charge(fd, *charge, charge_released), "reject a duplicate charge");
        REQUIRE(!ps5wl_radv_shared_map_retain(fd, (uint64_t)st.st_size + 1, &address),
                "reject a borrow beyond the descriptor extent");
        hold = ps5wl_radv_shared_map_retain(fd, (uint64_t)st.st_size, &address);
        REQUIRE(hold && address, "borrow producer's mapping for VirGL");
        REQUIRE(flexible_available() == producer_flex, "CPU borrow consumed no flexible memory");
        void *native = NULL;
        VK(vkMapMemory(a->device, a->memory, 0, ar.size, 0, &native));
        REQUIRE(native == address, "VirGL and Vulkan use the same address");
        vkUnmapMemory(a->device, a->memory);
        *borrow = address;
    } else {
        /* Establish the independent cost of the legacy CPU alias. */
        void *cpu_alias = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
        REQUIRE(cpu_alias != MAP_FAILED, "CPU-only shared alias");
        report("flexible cpu_alias_mapped=%zu", flexible_available());
        const volatile uint8_t *pages = cpu_alias;
        unsigned sample = 0;
        for (size_t off = 0; off < (size_t)st.st_size; off += 16384)
            sample += pages[off];
        report("flexible cpu_alias_touched=%zu checksum=%u", flexible_available(), sample);
        REQUIRE(munmap(cpu_alias, (size_t)st.st_size) == 0, "CPU-only shared alias unmap");
        report("flexible cpu_alias_unmapped=%zu", flexible_available());
    }
    const VkImportMemoryFdInfoKHR import = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
        .handleType = MEMORY_HANDLE, .fd = fd };
    dedicated.pNext = &import;
    dedicated.image = b->image;
    VkResult rc = vkAllocateMemory(b->device, &alloc, NULL, &b->memory);
    if (rc != VK_SUCCESS) {
        close(fd);
        fail("import opaque SHM", rc);
    }
    VK(vkBindImageMemory(b->device, b->image, b->memory, 0));
    if (hold) {
        void *native = NULL;
        VK(vkMapMemory(b->device, b->memory, 0, br.size, 0, &native));
        REQUIRE(native == *borrow, "native import reused producer's address");
        vkUnmapMemory(b->device, b->memory);
        REQUIRE(flexible_available() == producer_flex, "native import consumed no flexible memory");
        report("PASS single mapping CPU borrow and Vulkan import: flexible=%zu", producer_flex);
    }

    const VkImageSubresource sub = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT };
    VkSubresourceLayout al, bl;
    vkGetImageSubresourceLayout(a->device, a->image, &sub, &al);
    vkGetImageSubresourceLayout(b->device, b->image, &sub, &bl);
    REQUIRE(al.size == bl.size && al.offset == bl.offset && al.rowPitch == bl.rowPitch &&
            al.rowPitch >= extent.width * PIXEL_BYTES && al.offset <= ar.size && al.size <= ar.size - al.offset &&
            (extent.height - 1) * al.rowPitch + extent.width * PIXEL_BYTES <= al.size,
            "LINEAR layout fits shared extent");
    report("layout format=%u %ux%u type=%u flags=%#x bytes=%" PRIu64 " fd_bytes=%" PRIu64
           " alignment=%" PRIu64 " stride=%" PRIu64 " offset=%" PRIu64,
           (unsigned)format, extent.width, extent.height, type, properties->memoryTypes[type].propertyFlags,
           (uint64_t)ar.size, (uint64_t)st.st_size, (uint64_t)ar.alignment,
           (uint64_t)al.rowPitch, (uint64_t)al.offset);

    VkImageViewCreateInfo view = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = a->image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
        .subresourceRange = color_range };
    VK(vkCreateImageView(a->device, &view, NULL, &a->view));
    view.image = b->image;
    VK(vkCreateImageView(b->device, &view, NULL, &b->view));
    return hold;
}

static void
image_barrier(struct side *s, VkImageLayout old_layout, uint32_t from, uint32_t to,
              VkPipelineStageFlags src_stage, VkAccessFlags src_access,
              VkPipelineStageFlags dst_stage, VkAccessFlags dst_access)
{
    const VkImageMemoryBarrier barrier = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = src_access, .dstAccessMask = dst_access, .oldLayout = old_layout,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = from, .dstQueueFamilyIndex = to,
        .image = s->image, .subresourceRange = color_range };
    vkCmdPipelineBarrier(s->cmd, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1, &barrier);
}

static void
record(struct side *s, uint32_t family, unsigned frame, int first, VkExtent2D extent)
{
    VK(vkResetCommandPool(s->device, s->pool, 0));
    const VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VK(vkBeginCommandBuffer(s->cmd, &begin));
    if (first) {
        image_barrier(s, VK_IMAGE_LAYOUT_UNDEFINED, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                      VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    } else {
        image_barrier(s, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_EXTERNAL, family,
                      VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT,
                      VK_ACCESS_TRANSFER_READ_BIT);
        const VkBufferImageCopy copy = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageExtent = { extent.width, extent.height, 1 } };
        vkCmdCopyImageToBuffer(s->cmd, s->image, VK_IMAGE_LAYOUT_GENERAL, s->read_buffer, 1, &copy);
        const VkBufferMemoryBarrier host = { .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = s->read_buffer, .size = VK_WHOLE_SIZE };
        vkCmdPipelineBarrier(s->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 0, NULL, 1, &host, 0, NULL);
        image_barrier(s, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                      VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    }
    /* A render-target write, not a CPU copy/transfer clear. Distinct halves and
     * per-turn colors catch pitch, channel order and stale-frame errors. */
    const unsigned rgb = frame + 1;
    const VkRenderingAttachmentInfo attachment = { .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = s->view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .clearValue.color.float32 = { rgb & 1u, (rgb >> 1) & 1u, (rgb >> 2) & 1u, 1.0f } };
    const VkRenderingInfo rendering = { .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea.extent = extent, .layerCount = 1,
        .colorAttachmentCount = 1, .pColorAttachments = &attachment };
    const VkClearAttachment clear = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .clearValue.color.float32 = { !(rgb & 1u), !(rgb & 2u), !(rgb & 4u), 1.0f } };
    const VkClearRect right = { .rect = { .offset.x = extent.width / 2,
        .extent = { extent.width / 2, extent.height } }, .layerCount = 1 };
    vkCmdBeginRendering(s->cmd, &rendering);
    vkCmdClearAttachments(s->cmd, 1, &clear, 1, &right);
    vkCmdEndRendering(s->cmd);
    image_barrier(s, VK_IMAGE_LAYOUT_GENERAL, family, VK_QUEUE_FAMILY_EXTERNAL,
                  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                  VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
    VK(vkEndCommandBuffer(s->cmd));
}

static void
submit(struct side *s, int first)
{
    VK(vkResetFences(s->device, 1, &s->fence));
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkSubmitInfo submit_info = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = first ? 0 : 1, .pWaitSemaphores = &s->wait, .pWaitDstStageMask = &stage,
        .commandBufferCount = 1, .pCommandBuffers = &s->cmd,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &s->signal };
    VK(vkQueueSubmit(s->queue, 1, &submit_info, s->fence));
}

static void
handoff(struct side *from, struct side *to)
{
    DEVICE_PROC(from->device, GetSemaphoreFdKHR);
    DEVICE_PROC(to->device, ImportSemaphoreFdKHR);
    const VkSemaphoreGetFdInfoKHR get = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
        .semaphore = from->signal, .handleType = SYNC_HANDLE };
    int fd;
    VK(GetSemaphoreFdKHR(from->device, &get, &fd));
    const VkImportSemaphoreFdInfoKHR import = { .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
        .semaphore = to->wait, .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
        .handleType = SYNC_HANDLE, .fd = fd };
    VkResult rc = ImportSemaphoreFdKHR(to->device, &import);
    if (rc != VK_SUCCESS) {
        if (fd >= 0)
            close(fd);
        fail("import native SYNC_FD", rc);
    }
}

static void
verify(const struct side *s, unsigned writer_frame, VkFormat format, VkExtent2D extent)
{
    const unsigned rgb = writer_frame + 1;
    const unsigned red = format == VK_FORMAT_B8G8R8A8_UNORM ? 2 : 0;
    uint8_t left[] = { 0, 0, 0, 255 };
    left[red] = (rgb & 1) ? 255 : 0;
    left[1] = (rgb & 2) ? 255 : 0;
    left[2 - red] = (rgb & 4) ? 255 : 0;
    const uint8_t right[] = { 255 - left[0], 255 - left[1], 255 - left[2], 255 };
    for (unsigned y = 0; y < extent.height; y++) {
        for (unsigned x = 0; x < extent.width; x++) {
            const uint8_t *want = x < extent.width / 2 ? left : right;
            const uint8_t *have = &s->readback[(y * extent.width + x) * PIXEL_BYTES];
            if (memcmp(have, want, PIXEL_BYTES) != 0) {
                report("format=%u frame=%u x=%u y=%u have=%02x%02x%02x%02x want=%02x%02x%02x%02x",
                       (unsigned)format, writer_frame, x, y, have[0], have[1], have[2], have[3],
                       want[0], want[1], want[2], want[3]);
                fail("GPU alias pattern mismatch", VK_ERROR_UNKNOWN);
            }
        }
    }
}

static void
finish_side(struct side *s)
{
    vkDestroySemaphore(s->device, s->wait, NULL);
    vkDestroySemaphore(s->device, s->signal, NULL);
    vkDestroyFence(s->device, s->fence, NULL);
    vkDestroyCommandPool(s->device, s->pool, NULL);
    vkUnmapMemory(s->device, s->read_memory);
    vkDestroyBuffer(s->device, s->read_buffer, NULL);
    vkFreeMemory(s->device, s->read_memory, NULL);
    vkDestroyImageView(s->device, s->view, NULL);
    vkDestroyImage(s->device, s->image, NULL);
    vkFreeMemory(s->device, s->memory, NULL);
    vkDestroyDevice(s->device, NULL);
}

static void
run_format(VkPhysicalDevice physical, uint32_t family, const VkPhysicalDeviceMemoryProperties *properties,
           VkFormat format, VkExtent2D extent)
{
    const VkPhysicalDeviceExternalImageFormatInfo external = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, .handleType = MEMORY_HANDLE,
    };
    const VkPhysicalDeviceImageFormatInfo2 query = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
        .pNext = &external, .format = format, .type = VK_IMAGE_TYPE_2D, .tiling = VK_IMAGE_TILING_LINEAR,
        .usage = image_usage, .flags = VK_IMAGE_CREATE_ALIAS_BIT };
    VkExternalImageFormatProperties external_props = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES };
    VkImageFormatProperties2 props = { .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &external_props };
    VK(vkGetPhysicalDeviceImageFormatProperties2(physical, &query, &props));
    const VkExternalMemoryProperties p = external_props.externalMemoryProperties;
    const VkExternalMemoryFeatureFlags required = VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT |
        VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT;
    REQUIRE((p.externalMemoryFeatures & required) == required && (p.compatibleHandleTypes & MEMORY_HANDLE) &&
            props.imageFormatProperties.maxExtent.width >= extent.width &&
            props.imageFormatProperties.maxExtent.height >= extent.height,
            "external LINEAR image properties");

    struct side sides[2] = {0};
    for (unsigned i = 0; i < 2; i++)
        make_side(&sides[i], physical, family, properties, format, extent);
    report("flexible before format=%u %ux%u bytes=%zu",
           (unsigned)format, extent.width, extent.height, flexible_available());
    const uint8_t *borrow = NULL;
    uint64_t charge = 0;
    released_charge = 0;
    void *hold = bind_aliases(&sides[0], &sides[1], properties, format, extent, &borrow, &charge);
    report("flexible imported=%zu", flexible_available());

    for (unsigned frame = 0; frame <= ROUNDS; frame++) {
        struct side *s = &sides[frame & 1], *peer = &sides[(frame + 1) & 1];
        record(s, family, frame, frame == 0, extent);
        submit(s, frame == 0);
        /* Export this writer's completion before any CPU wait on it. When
         * the peer submits next, its wait is the imported sync dependency. */
        if (frame < ROUNDS)
            handoff(s, peer);
        if (frame) {
            /* Only wait on the peer's older work now, to reuse its pool and
             * readback buffer safely on the next turn. */
            VK(vkWaitForFences(peer->device, 1, &peer->fence, VK_TRUE, FENCE_NS));
            if (frame > 1)
                verify(peer, frame - 2, format, extent);
        }
    }
    struct side *last = &sides[ROUNDS & 1];
    VK(vkWaitForFences(last->device, 1, &last->fence, VK_TRUE, FENCE_NS));
    verify(last, ROUNDS - 1, format, extent);
    finish_side(&sides[0]);
    report("flexible exporter_destroyed=%zu", flexible_available());
    finish_side(&sides[1]);
    if (hold) {
        REQUIRE(released_charge == 0, "destroying both devices released a live consumer charge");
        const volatile uint8_t *pages = borrow;
        REQUIRE(pages[0] || pages[1] || pages[2], "CPU borrow outlives both Vulkan devices");
        ps5wl_radv_shared_map_release(hold);
        REQUIRE(released_charge == charge, "last consumer released exactly one charge");
        report("PASS flexible charge followed last mapping reference bytes=%" PRIu64, charge);
    }
    report("flexible released=%zu", flexible_available());
    report("format=%u %ux%u PASS %u alternating GPU writes/reads via native SYNC_FD",
           (unsigned)format, extent.width, extent.height, ROUNDS);
}

int
main(void)
{
    ps5_safety_identify();
    if (ps5log_init("ps5wl-venus-linear-alias", 9651))
        ps5_process_exit(1);
    struct ps5_app_info app = {0};
    const int running = sceSystemServiceGetAppIdOfRunningBigApp();
    const int app_rc = sceKernelGetAppInfo(getpid(), &app);
    report("foreground pid=%d app_info_rc=%#x app_id=%#x running=%#x",
           getpid(), app_rc, app.app_id, running);
    REQUIRE(running > 0 && app_rc == 0 && app.app_id == (uint32_t)running, "foreground title check");
    REQUIRE(ps5log_wait_client(5000) == 0, "prearmed capture client");

    const VkApplicationInfo info = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "PS5 Venus LINEAR SHM alias oracle", .apiVersion = VK_API_VERSION_1_3 };
    const VkInstanceCreateInfo create = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &info };
    VkInstance instance;
    VK(vkCreateInstance(&create, NULL, &instance));
    VkPhysicalDevice physical;
    uint32_t count = 1;
    VK(vkEnumeratePhysicalDevices(instance, &count, &physical));
    REQUIRE(count == 1, "PS5 RADV physical device");
    VkPhysicalDeviceProperties dev_props;
    vkGetPhysicalDeviceProperties(physical, &dev_props);
    report("device=%s", dev_props.deviceName);
    REQUIRE(strstr(dev_props.deviceName, "PlayStation 5"), "native PS5 RADV (not a model)");

    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, NULL);
    VkQueueFamilyProperties *queues = calloc(count, sizeof(*queues));
    REQUIRE(queues, "queue family properties");
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, queues);
    uint32_t family = 0;
    while (family < count && !(queues[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
        family++;
    free(queues);
    REQUIRE(family < count, "graphics queue");

    const VkPhysicalDeviceExternalSemaphoreInfo sem = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
        .handleType = SYNC_HANDLE };
    VkExternalSemaphoreProperties sync = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES };
    vkGetPhysicalDeviceExternalSemaphoreProperties(physical, &sem, &sync);
    const VkExternalSemaphoreFeatureFlags sem_flags = VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT |
        VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT;
    REQUIRE((sync.externalSemaphoreFeatures & sem_flags) == sem_flags, "native SYNC_FD import and export");

    VkPhysicalDeviceMemoryProperties properties;
    vkGetPhysicalDeviceMemoryProperties(physical, &properties);
    const VkExtent2D sizes[] = {{ 1920, 1080 }, { 3840, 2160 }};
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        run_format(physical, family, &properties, VK_FORMAT_B8G8R8A8_UNORM, sizes[i]);
        run_format(physical, family, &properties, VK_FORMAT_R8G8B8A8_UNORM, sizes[i]);
    }
    vkDestroyInstance(instance, NULL);
    report("PASS native opaque SHM LINEAR image alias and fence handoff in both directions");
    ps5log_flush_wait(1000);
    ps5_process_exit(0);
}
