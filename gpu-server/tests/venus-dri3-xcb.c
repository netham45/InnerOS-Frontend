/* SPDX-License-Identifier: MIT */
/* Run inside the guest against Xwayland and the stock Venus ICD.
 * cc -O2 -Wall -Wextra venus-dri3-xcb.c -o venus-dri3-xcb \
 *    -pthread -ldl -Wl,--export-dynamic \
 *    $(pkg-config --cflags --libs libdrm vulkan xcb xcb-dri3 xcb-present)
 * timeout 35s ./venus-dri3-xcb 1920 1080; repeat with 3840 2160.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <xcb/dri3.h>
#include <xcb/present.h>
#include <virtgpu_drm.h>
#include <xf86drm.h>
#include <xcb/xcbext.h>

#define DMABUF VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
#define SYNC_FD VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT

static VkDevice device;
static VkSemaphore gate;
static uint64_t waiting;
static PFN_vkGetMemoryFdKHR memory_fd;
static PFN_vkGetSemaphoreFdKHR semaphore_fd;
static PFN_vkGetImageDrmFormatModifierPropertiesEXT get_modifier;
static int (*real_drm_ioctl)(int, unsigned long, void *);

/* Stock Venus may block in vkGetSemaphoreFdKHR. Its simulated syncobjs use
 * the real virtgpu execbuffer out-fence, not a libdrm syncobj export. Borrow
 * that fence before Venus waits, without modifying the submit or its result. */
static _Thread_local int capture_sync_file = -1;

int drmIoctl(int fd, unsigned long request, void *arg)
{
    const int ret = real_drm_ioctl(fd, request, arg);
    /* Older libdrm headers omit ring_idx, the u32 right after fence_fd in
     * the virtgpu ioctl. Match the opcode and check the caller's ABI size. */
    const size_t ring_offset = offsetof(struct drm_virtgpu_execbuffer, fence_fd) + sizeof(int32_t);
    uint32_t ring;
    if (!ret && capture_sync_file >= 0 &&
        _IOC_TYPE(request) == _IOC_TYPE(DRM_IOCTL_VIRTGPU_EXECBUFFER) &&
        _IOC_NR(request) == _IOC_NR(DRM_IOCTL_VIRTGPU_EXECBUFFER) &&
        _IOC_SIZE(request) >= ring_offset + sizeof(ring)) {
        const struct drm_virtgpu_execbuffer *exec = arg;
        memcpy(&ring, (const char *)arg + ring_offset, sizeof(ring));
        /* Do not capture the CPU-ring fence used to initialize the simulator. */
        if ((exec->flags & VIRTGPU_EXECBUF_FENCE_FD_OUT) && ring != 0) {
            const int copy = fcntl(exec->fence_fd, F_DUPFD_CLOEXEC, 0);
            if (write(capture_sync_file, &copy, sizeof(copy)) != sizeof(copy) && copy >= 0)
                close(copy);
            capture_sync_file = -1;
        }
    }
    return ret;
}

static VkResult signal_gate(void)
{
    const VkSemaphoreSignalInfo si = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
                                       .semaphore = gate, .value = waiting };
    waiting = 0;
    return vkSignalSemaphore(device, &si);
}

static void fail(const char *step, long result)
{
    fprintf(stderr, "FAIL %s result=%ld errno=%d\n", step, result, errno);
    if (waiting)
        (void)signal_gate();
    exit(1);
}

static void vk(VkResult result, const char *step)
{
    if (result != VK_SUCCESS)
        fail(step, result);
}

static void xcheck(xcb_connection_t *x, xcb_void_cookie_t request, const char *step)
{
    xcb_generic_error_t *error = xcb_request_check(x, request);
    if (error)
        fail(step, error->error_code);
}

static int export_memory(VkDeviceMemory mem)
{
    const VkMemoryGetFdInfoKHR info = { .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
                                        .memory = mem, .handleType = DMABUF };
    int fd = -1;
    vk(memory_fd(device, &info, &fd), "export guest PRIME fd");
    if (fd < 0)
        fail("guest PRIME fd", fd);
    return fd;
}

static int export_fence(int fd, uint32_t flags)
{
    struct dma_buf_export_sync_file request = { .flags = flags, .fd = -1 };
    if (ioctl(fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &request) || request.fd < 0)
        fail("export dma-buf reservation as sync-file", request.fd);
    return request.fd;
}

static void import_fence(int fd, int sync_fd)
{
    struct dma_buf_import_sync_file request = { .flags = DMA_BUF_SYNC_WRITE, .fd = sync_fd };
    if (ioctl(fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &request))
        fail("install sync-file on dma-buf reservation", -1);
}

static void probe_plain_host_memory(VkPhysicalDevice physical, bool test_bound)
{
    const VkBufferCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = 4096, .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VkBuffer buffer;
    vk(vkCreateBuffer(device, &ci, NULL, &buffer), "create plain 4 KiB uniform buffer");
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, buffer, &req);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(physical, &mp);
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = 0;
    for (; type < mp.memoryTypeCount; ++type)
        if ((req.memoryTypeBits & (UINT32_C(1) << type)) &&
            (mp.memoryTypes[type].propertyFlags & host) == host)
            break;
    if (type == mp.memoryTypeCount)
        fail("find plain coherent uniform-buffer memory type", req.memoryTypeBits);
    printf("TEST plain host-visible uniform requirements=%llu type=%u\n",
           (unsigned long long)req.size, type);
    VkMemoryAllocateInfo alloc = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = 4096, .memoryTypeIndex = type };
    VkDeviceMemory small;
    vk(vkAllocateMemory(device, &alloc, NULL, &small), "allocate plain 4 KiB host-visible memory");
    void *mapped;
    vk(vkMapMemory(device, small, 0, 4096, 0, &mapped), "map plain 4 KiB host-visible memory");
    ((uint8_t *)mapped)[0] = 0x5a;
    ((uint8_t *)mapped)[4095] = 0xa5;
    vkUnmapMemory(device, small);
    vk(vkMapMemory(device, small, 0, 4096, 0, &mapped), "remap plain 4 KiB host-visible memory");
    if (((uint8_t *)mapped)[0] != 0x5a || ((uint8_t *)mapped)[4095] != 0xa5)
        fail("plain 4 KiB Venus memory keeps writes across remap", -1);
    vkUnmapMemory(device, small);
    vkFreeMemory(device, small, NULL);
    if (!test_bound) {
        /* FreeBSD lavapipe has raw non-exportable backing only in the opt-in
         * oracle. PS5 RADV provides that backing even with Direct disabled;
         * the stock vkcube PS5 acceptance exercises the bound case there. */
        vkDestroyBuffer(device, buffer, NULL);
        puts("PASS plain 4 KiB Venus allocate/map/remap (FreeBSD Direct-off oracle)");
        return;
    }
    alloc.allocationSize = req.size > 4096 ? req.size : 4096;
    printf("TEST plain host-visible bound allocation=%llu\n", (unsigned long long)alloc.allocationSize);
    VkDeviceMemory bound;
    vk(vkAllocateMemory(device, &alloc, NULL, &bound), "allocate plain uniform-buffer memory");
    vk(vkBindBufferMemory(device, buffer, bound, 0), "bind plain uniform buffer");
    vk(vkMapMemory(device, bound, 0, 4096, 0, &mapped), "map plain uniform buffer");
    ((uint8_t *)mapped)[0] = 0x35;
    vkUnmapMemory(device, bound);
    vkDestroyBuffer(device, buffer, NULL);
    vkFreeMemory(device, bound, NULL);
    printf("PASS plain 4 KiB Venus allocate/map/remap, uniform buffer bind (requirements=%llu)\n",
           (unsigned long long)req.size);
}

static void probe_unbound_memory(void)
{
    const VkExportMemoryAllocateInfo exp = { .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
                                             .handleTypes = DMABUF };
    const VkMemoryAllocateInfo alloc = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &exp,
                                         .allocationSize = 4096, .memoryTypeIndex = 0 };
    VkDeviceMemory mem;
    vk(vkAllocateMemory(device, &alloc, NULL, &mem), "allocate WSI's unbound 4 KiB type-0 probe");
    int fd = export_memory(mem);
    int sync_fd = export_fence(fd, DMA_BUF_SYNC_RW);
    import_fence(fd, sync_fd);
    close(sync_fd);
    close(fd);
    vkFreeMemory(device, mem, NULL);
    puts("PASS unbound 4 KiB type-0 export and sync-file round trip");
}

struct image {
    VkImage vk;
    VkDeviceMemory mem;
    xcb_pixmap_t pixmap;
    VkDeviceSize offset;
    uint32_t memory_type;
    int fd;
};

static bool supports_image(VkPhysicalDevice physical, VkFormat format, uint64_t modifier)
{
    const VkPhysicalDeviceExternalImageFormatInfo ext = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, .handleType = DMABUF,
    };
    const VkPhysicalDeviceImageDrmFormatModifierInfoEXT mod = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT, .pNext = &ext,
        .drmFormatModifier = modifier, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    const VkPhysicalDeviceImageFormatInfo2 info = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, .pNext = &mod,
        .format = format, .type = VK_IMAGE_TYPE_2D, .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
    };
    VkExternalImageFormatProperties ext_props = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES };
    VkImageFormatProperties2 props = { .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &ext_props };
    VkResult result = vkGetPhysicalDeviceImageFormatProperties2(physical, &info, &props);
    if (result == VK_ERROR_FORMAT_NOT_SUPPORTED)
        return false;
    vk(result, "query LINEAR external image support");
    return ext_props.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT;
}

static struct image create_image(VkPhysicalDevice physical, xcb_connection_t *x,
                                 xcb_screen_t *screen, uint16_t w, uint16_t h, VkFormat format)
{
    static const uint64_t linear = 0;
    const VkExternalMemoryImageCreateInfo ext = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, .handleTypes = DMABUF,
    };
    const VkImageDrmFormatModifierListCreateInfoEXT mod = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT, .pNext = &ext,
        .drmFormatModifierCount = 1, .pDrmFormatModifiers = &linear,
    };
    const VkImageCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &mod,
        .imageType = VK_IMAGE_TYPE_2D, .format = format, .extent = { w, h, 1 },
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    struct image image = { .fd = -1 };
    vk(vkCreateImage(device, &ci, NULL, &image.vk), "create dedicated LINEAR image");
    VkImageDrmFormatModifierPropertiesEXT actual = { .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT };
    vk(get_modifier(device, image.vk, &actual), "get actual DRM modifier");
    if (actual.drmFormatModifier != linear)
        fail("nonlinear layout", actual.drmFormatModifier);
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(device, image.vk, &mr);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(physical, &mp);
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = 0;
    for (; type < mp.memoryTypeCount; ++type)
        if ((mr.memoryTypeBits & (UINT32_C(1) << type)) &&
            (mp.memoryTypes[type].propertyFlags & host) == host)
            break;
    if (type == mp.memoryTypeCount)
        fail("coherent external memory type", mr.memoryTypeBits);
    image.memory_type = type;
    const VkMemoryDedicatedAllocateInfo ded = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
                                                .image = image.vk };
    const VkExportMemoryAllocateInfo exp = { .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
                                             .pNext = &ded, .handleTypes = DMABUF };
    const VkMemoryAllocateInfo alloc = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &exp,
                                         .allocationSize = mr.size, .memoryTypeIndex = type };
    vk(vkAllocateMemory(device, &alloc, NULL, &image.mem), "allocate external memory");
    vk(vkBindImageMemory(device, image.vk, image.mem, 0), "bind external image");
    image.fd = export_memory(image.mem);
    const VkImageSubresource sr = { .aspectMask = VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT };
    VkSubresourceLayout layout;
    vkGetImageSubresourceLayout(device, image.vk, &sr, &layout);
    if (layout.rowPitch < 4u * w || layout.rowPitch > UINT32_MAX || layout.offset > UINT32_MAX)
        fail("valid linear row stride", layout.rowPitch);
    image.offset = layout.offset;
    const int pass = dup(image.fd);
    if (pass < 0)
        fail("duplicate PRIME fd for Xwayland", pass);
    image.pixmap = xcb_generate_id(x);
    xcheck(x, xcb_dri3_pixmap_from_buffers_checked(x, image.pixmap, screen->root, 1,
               w, h, layout.rowPitch, layout.offset, 0, 0, 0, 0, 0, 0,
               screen->root_depth, 32, linear, &pass), "DRI3 PixmapFromBuffers");
    return image;
}

static const VkImageSubresourceRange color = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

static void fill(VkQueue queue, VkCommandPool pool, const struct image *image,
                 VkSemaphore completion, uint64_t epoch)
{
    const VkCommandBufferAllocateInfo alloc = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkCommandBuffer cmd;
    vk(vkAllocateCommandBuffers(device, &alloc, &cmd), "allocate command buffer");
    const VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                             .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vk(vkBeginCommandBuffer(cmd, &begin), "begin clear");
    const VkImageMemoryBarrier transition = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image->vk, .subresourceRange = color };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &transition);
    const VkClearColorValue green = { .float32 = { 0, 1, 0, 1 } };
    vkCmdClearColorImage(cmd, image->vk, VK_IMAGE_LAYOUT_GENERAL, &green, 1, &color);
    /* The PRIME consumer reads the shared image through a CPU mapping. */
    const VkMemoryBarrier publish = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &publish, 0, NULL, 0, NULL);
    vk(vkEndCommandBuffer(cmd), "end clear");
    const VkTimelineSemaphoreSubmitInfo timeline = { .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &epoch };
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    const VkSubmitInfo submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &timeline,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &gate, .pWaitDstStageMask = &stage,
        .commandBufferCount = 1, .pCommandBuffers = &cmd,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &completion };
    vk(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE), "submit waiting green clear");
    waiting = epoch;
}

static bool green_pixel(xcb_get_image_reply_t *reply)
{
    if (!reply || xcb_get_image_data_length(reply) < 4)
        return false;
    const uint8_t *data = xcb_get_image_data(reply);
    return data[0] == 0 && data[1] == 255 && data[2] == 0;
}

static void report_producer(const struct image *image, const char *phase)
{
    void *mapping;
    const VkResult result = vkMapMemory(device, image->mem, 0, VK_WHOLE_SIZE, 0, &mapping);
    if (result == VK_SUCCESS) {
        const uint8_t *data = (const uint8_t *)mapping + image->offset;
        fprintf(stderr, "%s: Venus producer offset %llu pixel %02x %02x %02x %02x\n",
                phase, (unsigned long long)image->offset, data[0], data[1], data[2], data[3]);
        vkUnmapMemory(device, image->mem);
    } else {
        fprintf(stderr, "%s: could not map Venus producer: %d\n", phase, result);
    }
}

/* Sample the image through the Vulkan transfer path, independently of the
 * layout offset used by the direct map and by DRI3. Only run on failure. */
static void report_vulkan_image(const struct image *image, VkQueue queue, VkCommandPool pool)
{
    const VkBufferCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VkBuffer buffer;
    vk(vkCreateBuffer(device, &ci, NULL, &buffer), "create diagnostic readback buffer");
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, buffer, &req);
    if (!(req.memoryTypeBits & (UINT32_C(1) << image->memory_type)))
        fail("diagnostic readback requires the test's coherent memory type", req.memoryTypeBits);
    const VkMemoryAllocateInfo alloc = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size, .memoryTypeIndex = image->memory_type };
    VkDeviceMemory memory;
    vk(vkAllocateMemory(device, &alloc, NULL, &memory), "allocate diagnostic readback buffer");
    vk(vkBindBufferMemory(device, buffer, memory, 0), "bind diagnostic readback buffer");
    const VkCommandBufferAllocateInfo ca = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkCommandBuffer cmd;
    vk(vkAllocateCommandBuffers(device, &ca, &cmd), "allocate diagnostic readback command");
    const VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vk(vkBeginCommandBuffer(cmd, &begin), "begin diagnostic image readback");
    const VkMemoryBarrier acquire = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 1, &acquire, 0, NULL, 0, NULL);
    const VkBufferImageCopy region = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { 1, 1, 1 } };
    vkCmdCopyImageToBuffer(cmd, image->vk, VK_IMAGE_LAYOUT_GENERAL, buffer, 1, &region);
    const VkMemoryBarrier publish = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &publish, 0, NULL, 0, NULL);
    vk(vkEndCommandBuffer(cmd), "end diagnostic image readback");
    const VkSubmitInfo submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1, .pCommandBuffers = &cmd };
    vk(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE), "submit diagnostic image readback");
    vk(vkQueueWaitIdle(queue), "finish diagnostic image readback");
    void *mapping;
    vk(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &mapping), "map diagnostic image readback");
    const uint8_t *data = mapping;
    fprintf(stderr, "Vulkan image-to-buffer pixel %02x %02x %02x %02x\n",
            data[0], data[1], data[2], data[3]);
    vkUnmapMemory(device, memory);
    vkDestroyBuffer(device, buffer, NULL);
    vkFreeMemory(device, memory, NULL);
    vkFreeCommandBuffers(device, pool, 1, &cmd);
}

static void report_x11_pixel(const xcb_get_image_reply_t *reply)
{
    if (reply) {
        const int size = xcb_get_image_data_length(reply);
        fprintf(stderr, "Xwayland GetImage depth=%u bytes=%d\n", reply->depth, size);
        if (size >= 4) {
            const uint8_t *data = xcb_get_image_data(reply);
            fprintf(stderr, "Xwayland pixel %02x %02x %02x %02x\n", data[0], data[1], data[2], data[3]);
        }
    } else {
        fputs("Xwayland GetImage returned no reply\n", stderr);
    }
}

struct sync_export {
    VkSemaphore semaphore;
    int pipe_fd;
    int fd;
    VkResult result;
};

static void *get_sync_file(void *arg)
{
    struct sync_export *sync = arg;
    capture_sync_file = sync->pipe_fd;
    const VkSemaphoreGetFdInfoKHR info = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
                                          .semaphore = sync->semaphore, .handleType = SYNC_FD };
    sync->result = semaphore_fd(device, &info, &sync->fd);
    close(sync->pipe_fd);
    return NULL;
}

struct x11_read {
    xcb_connection_t *connection;
    xcb_pixmap_t pixmap;
    xcb_drawable_t scratch;
    xcb_gcontext_t gc;
    int phase_fd;
    xcb_get_image_reply_t *pixel;
    xcb_generic_error_t *error;
    xcb_generic_error_t *copy_error;
};

/* Even XCB calls that appear nonblocking can wait on the connection. The
 * Vulkan producer must be released by a thread that never touches XCB. */
static void *read_x11_pixel(void *arg)
{
    struct x11_read *reader = arg;
    xcb_connection_t *x = reader->connection;
    puts("TEST queuing Xwayland CopyArea");
    const xcb_void_cookie_t copy = xcb_copy_area_checked(x, reader->pixmap,
        reader->scratch, reader->gc, 0, 0, 0, 0, 1, 1);
    puts("TEST queuing Xwayland GetImage");
    const xcb_get_image_cookie_t check = xcb_get_image(x, XCB_IMAGE_FORMAT_Z_PIXMAP,
        reader->scratch, 0, 0, 1, 1, UINT32_MAX);
    puts("TEST flushing Xwayland requests");
    if (xcb_flush(x) > 0 && write(reader->phase_fd, "S", 1) == 1) {
        reader->pixel = xcb_get_image_reply(x, check, &reader->error);
        if (write(reader->phase_fd, "R", 1) != 1)
            perror("notify completed Xwayland read");
        reader->copy_error = xcb_request_check(x, copy);
    }
    close(reader->phase_fd);
    return NULL;
}

static void await_x11_phase(struct pollfd *phase, int timeout, char wanted, const char *step)
{
    char what = 0;
    const int ret = poll(phase, 1, timeout);
    if (ret != 1 || !(phase->revents & POLLIN) || read(phase->fd, &what, 1) != 1 ||
        what != wanted)
        fail(step, ret < 0 ? -errno : phase->revents);
}

static void verify(xcb_connection_t *x, xcb_drawable_t scratch, xcb_gcontext_t gc,
                   const struct image *image, VkQueue queue, VkCommandPool pool, uint64_t epoch)
{
    const VkExportSemaphoreCreateInfo ext = { .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
                                             .handleTypes = SYNC_FD };
    const VkSemaphoreCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &ext };
    VkSemaphore completion;
    vk(vkCreateSemaphore(device, &ci, NULL, &completion), "create exportable writer semaphore");
    fill(queue, pool, image, completion, epoch);
    printf("TEST image %llu: queued the blocked Vulkan writer\n", (unsigned long long)epoch);
    int notice[2], fd = -1;
    if (pipe(notice))
        fail("capture real pending writer sync-file", -1);
    struct sync_export sync = { .semaphore = completion, .pipe_fd = notice[1], .fd = -1 };
    pthread_t export_thread;
    const int thread_error = pthread_create(&export_thread, NULL, get_sync_file, &sync);
    if (thread_error)
        fail("start semaphore export", thread_error);
    struct pollfd capture = { .fd = notice[0], .events = POLLIN };
    const int ready = poll(&capture, 1, 3000);
    if (ready != 1 || !(capture.revents & POLLIN))
        fail("observe the stock Venus GPU out-fence before waiting", ready < 0 ? -errno : capture.revents);
    if (read(notice[0], &fd, sizeof(fd)) != sizeof(fd) || fd < 0)
        fail("duplicate pending Venus GPU out-fence", fd);
    puts("TEST received the real Venus execbuffer out-fence");
    close(notice[0]);
    import_fence(image->fd, fd);
    close(fd);
    struct pollfd fence = { .fd = export_fence(image->fd, DMA_BUF_SYNC_READ), .events = POLLIN };
    if (poll(&fence, 1, 0) != 0)
        fail("writer reservation failed to retain pending fence", fence.revents);
    puts("TEST shared PRIME reservation now carries the pending writer fence");

    int phases[2];
    if (pipe(phases))
        fail("create Xwayland reader phase pipe", -1);
    struct x11_read reader = { .connection = x, .pixmap = image->pixmap,
        .scratch = scratch, .gc = gc, .phase_fd = phases[1] };
    pthread_t reader_thread;
    const int reader_error = pthread_create(&reader_thread, NULL, read_x11_pixel, &reader);
    if (reader_error)
        fail("start Xwayland reader", reader_error);
    struct pollfd phase = { .fd = phases[0], .events = POLLIN };
    await_x11_phase(&phase, 3000, 'S', "flush Xwayland CopyArea and GetImage");
    const int early = poll(&phase, 1, 100);
    if (early < 0)
        fail("check for an early Xwayland reply", -errno);
    /* Xwayland itself may take time to issue its reads; verify the actual
     * sync-file, not just the absence of an early X11 reply. */
    if (poll(&fence, 1, 0) != 0)
        fail("PRIME writer fence retired while the Vulkan timeline was still closed", fence.revents);
    puts("TEST signaling the writer gate after testing for an early X11 reply");
    vk(signal_gate(), "release writer timeline gate");
    puts("TEST writer gate signal submitted");
    if (poll(&fence, 1, 5000) != 1 || !(fence.revents & POLLIN))
        fail("writer fence did not retire after signaling the timeline", fence.revents);
    if (pthread_join(export_thread, NULL))
        fail("join writer semaphore export", -1);
    vk(sync.result, "finish writer semaphore export");
    puts("TEST writer fence retired and Vulkan sync-file export returned");
    if (sync.fd >= 0)
        close(sync.fd);
    if (early)
        fail("Xwayland returned before producer completion", phase.revents);
    await_x11_phase(&phase, 5000, 'R', "get the Xwayland pixel after producer completion");
    if (pthread_join(reader_thread, NULL))
        fail("join Xwayland reader", -1);
    close(phase.fd);
    if (reader.copy_error)
        fail("Xwayland CopyArea X11 error", reader.copy_error->error_code);
    if (reader.error)
        fail("Xwayland GetImage X11 error", reader.error->error_code);
    if (!green_pixel(reader.pixel)) {
        report_x11_pixel(reader.pixel);
        report_producer(image, "after sync-file");
        vk(vkQueueWaitIdle(queue), "retire writer for diagnostic readback only");
        report_producer(image, "after queue idle");
        report_vulkan_image(image, queue, pool);
        fail("VirGL consumed the expected GPU-written pixel", -1);
    }
    puts("PASS Xwayland read the new pixel after the writer fence");
    close(fence.fd);
    free(reader.pixel);
    vk(vkQueueWaitIdle(queue), "retire the test writer");
    puts("TEST Vulkan writer queue idle");
    vkDestroySemaphore(device, completion, NULL);
}

static void report_present_window(xcb_connection_t *x, xcb_window_t window, xcb_pixmap_t pixmap)
{
    xcb_get_window_attributes_reply_t *attrs = xcb_get_window_attributes_reply(
        x, xcb_get_window_attributes(x, window), NULL);
    xcb_get_geometry_reply_t *win = xcb_get_geometry_reply(x, xcb_get_geometry(x, window), NULL);
    xcb_get_geometry_reply_t *image = xcb_get_geometry_reply(x, xcb_get_geometry(x, pixmap), NULL);
    if (!attrs || !win || !image)
        fail("inspect Present window and PRIME pixmap", xcb_connection_has_error(x));
    fprintf(stderr, "Present geometry window=%ux%u map_state=%u pixmap=%ux%u\n",
            win->width, win->height, attrs->map_state, image->width, image->height);
    free(attrs);
    free(win);
    free(image);
}

static void present_and_wait_for_reuse(xcb_connection_t *x, xcb_special_event_t *events,
                                       xcb_window_t window, struct image *image, uint32_t serial,
                                       VkQueue queue)
{
    report_present_window(x, window, image->pixmap);
    xcheck(x, xcb_present_pixmap_checked(x, window, image->pixmap, serial,
               0, 0, 0, 0, 0, 0, 0, XCB_PRESENT_OPTION_COPY, 0, 0, 0, 0, NULL), "Present the PRIME pixmap");
    printf("TEST Present queued serial=%u\n", serial);
    bool complete = false, idle = false;
    struct timespec tick;
    if (clock_gettime(CLOCK_MONOTONIC, &tick))
        fail("start Present idle deadline", -errno);
    const uint64_t deadline_ms = (uint64_t)tick.tv_sec * 1000 + tick.tv_nsec / 1000000 + 5000;
    while (!complete || !idle) {
        xcb_generic_event_t *event = xcb_poll_for_special_event(x, events);
        if (!event) {
            if (xcb_connection_has_error(x))
                fail("receive Present events", xcb_connection_has_error(x));
            if (clock_gettime(CLOCK_MONOTONIC, &tick))
                fail("sample Present idle deadline", -errno);
            if ((uint64_t)tick.tv_sec * 1000 + tick.tv_nsec / 1000000 >= deadline_ms) {
                xcb_generic_event_t *ordinary = xcb_poll_for_event(x);
                if (ordinary) {
                    fprintf(stderr, "Present ordinary event response=%u\n", ordinary->response_type);
                    free(ordinary);
                }
                fail("Present Complete and IdleNotify within five seconds", (complete ? 2 : 0) | idle);
            }
            const struct timespec pause = { .tv_nsec = 10 * 1000 * 1000 };
            nanosleep(&pause, NULL);
            continue;
        }
        const xcb_present_generic_event_t *generic = (void *)event;
        if (generic->evtype == XCB_PRESENT_COMPLETE_NOTIFY) {
            const xcb_present_complete_notify_event_t *done = (void *)event;
            fprintf(stderr, "Present Complete event serial=%u kind=%u mode=%u\n",
                    done->serial, done->kind, done->mode);
            if (done->mode == XCB_PRESENT_COMPLETE_MODE_SKIP)
                report_present_window(x, window, image->pixmap);
            complete |= done->serial == serial && done->kind == XCB_PRESENT_COMPLETE_KIND_PIXMAP &&
                        done->mode != XCB_PRESENT_COMPLETE_MODE_SKIP;
            if (done->serial == serial)
                printf("TEST Present complete serial=%u mode=%u\n", serial, done->mode);
        } else if (generic->evtype == XCB_PRESENT_IDLE_NOTIFY) {
            const xcb_present_idle_notify_event_t *done = (void *)event;
            fprintf(stderr, "Present Idle event serial=%u pixmap=%#x expected=%#x\n",
                    done->serial, done->pixmap, image->pixmap);
            idle |= done->serial == serial && done->pixmap == image->pixmap;
            if (idle)
                printf("TEST Present idle serial=%u\n", serial);
        } else {
            fprintf(stderr, "Present unexpected special event type=%u\n", generic->evtype);
        }
        free(event);
    }
    const int fd = export_fence(image->fd, DMA_BUF_SYNC_WRITE);
    PFN_vkImportSemaphoreFdKHR import = (PFN_vkImportSemaphoreFdKHR)
        vkGetDeviceProcAddr(device, "vkImportSemaphoreFdKHR");
    if (!import)
        fail("find Vulkan reader-fence import", -1);
    const VkSemaphoreCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VkSemaphore reused;
    vk(vkCreateSemaphore(device, &ci, NULL, &reused), "create acquire semaphore");
    const VkImportSemaphoreFdInfoKHR in = { .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
        .semaphore = reused, .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
        .handleType = SYNC_FD, .fd = fd };
    vk(import(device, &in), "import the consumer reservation into Venus");
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkSubmitInfo submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &reused, .pWaitDstStageMask = &stage };
    vk(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE), "wait on the consumer before producer reuse");
    puts("TEST Venus queued its wait on the consumer reservation");
    vk(vkQueueWaitIdle(queue), "consumer-to-producer synchronization completed");
    vkDestroySemaphore(device, reused, NULL);
}

int main(int argc, char **argv)
{
    const bool plain_only = argc == 2 && !strcmp(argv[1], "--plain-memory-only");
    if (!plain_only && (argc != 3 || ((strcmp(argv[1], "1920") || strcmp(argv[2], "1080")) &&
                                         (strcmp(argv[1], "3840") || strcmp(argv[2], "2160"))))) {
        fprintf(stderr, "usage: %s {1920 1080 | 3840 2160 | --plain-memory-only}\n", argv[0]);
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    void *drm = dlopen("libdrm.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!drm || !(real_drm_ioctl = dlsym(drm, "drmIoctl")))
        fail("find libdrm's real ioctl entry point", -1);
    const uint16_t w = plain_only ? 0 : atoi(argv[1]), h = plain_only ? 0 : atoi(argv[2]);
    const VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2 };
    const VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst;
    vk(vkCreateInstance(&ici, NULL, &inst), "create instance");
    uint32_t n = 0;
    vk(vkEnumeratePhysicalDevices(inst, &n, NULL), "count physical devices");
    VkPhysicalDevice *physical = calloc(n, sizeof(*physical));
    if (!physical)
        fail("allocate physical devices", n);
    vk(vkEnumeratePhysicalDevices(inst, &n, physical), "enumerate physical devices");
    VkPhysicalDevice venus = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(physical[i], &props);
        if (strstr(props.deviceName, "Venus"))
            venus = physical[i];
    }
    free(physical);
    if (!venus)
        fail("choose stock Venus physical device", n);
    const VkFormat formats[] = { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM };
    if (!plain_only)
        for (uint32_t i = 0; i < 2; ++i)
            if (!supports_image(venus, formats[i], 0) ||
                supports_image(venus, formats[i], UINT64_C(0x7f00000000001234)))
                fail("reject unknown modifiers and support LINEAR only", formats[i]);
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(venus, &qn, NULL);
    VkQueueFamilyProperties *props = calloc(qn, sizeof(*props));
    if (!props)
        fail("allocate queue family list", qn);
    vkGetPhysicalDeviceQueueFamilyProperties(venus, &qn, props);
    uint32_t qf = 0;
    while (qf < qn && !(props[qf].queueFlags & VK_QUEUE_GRAPHICS_BIT))
        ++qf;
    free(props);
    if (qf == qn)
        fail("choose graphics queue", qn);
    const float priority = 1;
    const VkDeviceQueueCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = qf, .queueCount = 1, .pQueuePriorities = &priority };
    const char *const extensions[] = { VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME };
    const VkPhysicalDeviceTimelineSemaphoreFeatures timeline = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, .timelineSemaphore = VK_TRUE };
    const VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = plain_only ? NULL : &timeline,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi,
        .enabledExtensionCount = plain_only ? 0 : 4,
        .ppEnabledExtensionNames = plain_only ? NULL : extensions };
    vk(vkCreateDevice(venus, &dci, NULL, &device),
       plain_only ? "create plain Venus device" : "create external-memory device");
    probe_plain_host_memory(venus, !plain_only);
    if (plain_only) {
        vkDestroyDevice(device, NULL);
        vkDestroyInstance(inst, NULL);
        return 0;
    }
    memory_fd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(device, "vkGetMemoryFdKHR");
    semaphore_fd = (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(device, "vkGetSemaphoreFdKHR");
    get_modifier = (PFN_vkGetImageDrmFormatModifierPropertiesEXT)vkGetDeviceProcAddr(device, "vkGetImageDrmFormatModifierPropertiesEXT");
    if (!memory_fd || !semaphore_fd || !get_modifier)
        fail("load FD and modifier commands", -1);
    VkQueue queue;
    vkGetDeviceQueue(device, qf, 0, &queue);
    const VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = qf };
    VkCommandPool pool;
    vk(vkCreateCommandPool(device, &pci, NULL, &pool), "make command pool");
    const VkSemaphoreTypeCreateInfo type = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                             .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE };
    const VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type };
    vk(vkCreateSemaphore(device, &sci, NULL, &gate), "make producer gate");
    probe_unbound_memory();

    int screen_number;
    xcb_connection_t *x = xcb_connect(NULL, &screen_number);
    if (xcb_connection_has_error(x))
        fail("connect to guest Xwayland", xcb_connection_has_error(x));
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(x));
    while (screen_number--)
        xcb_screen_next(&it);
    xcb_screen_t *screen = it.data;
    xcb_dri3_query_version_reply_t *dri3 = xcb_dri3_query_version_reply(x, xcb_dri3_query_version(x, 1, 2), NULL);
    xcb_present_query_version_reply_t *present = xcb_present_query_version_reply(x, xcb_present_query_version(x, 1, 2), NULL);
    if (!screen || !dri3 || dri3->major_version != 1 || dri3->minor_version < 2 || !present)
        fail("Xwayland supports DRI3 1.2 and Present", -1);
    free(dri3);
    free(present);
    xcb_pixmap_t scratch = xcb_generate_id(x);
    xcheck(x, xcb_create_pixmap_checked(x, screen->root_depth, scratch, screen->root, 1, 1), "create scratch pixmap");
    xcb_gcontext_t gc = xcb_generate_id(x);
    xcheck(x, xcb_create_gc_checked(x, gc, scratch, 0, NULL), "create scratch GC");
    xcb_window_t window = xcb_generate_id(x);
    xcheck(x, xcb_create_window_checked(x, screen->root_depth, window, screen->root, 0, 0, w, h,
               0, XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, 0, NULL), "create Present window");
    const xcb_present_event_t present_id = xcb_generate_id(x);
    xcb_special_event_t *events = xcb_register_for_special_xge(x, &xcb_present_id, present_id, NULL);
    if (!events)
        fail("register for Present events", -1);
    xcheck(x, xcb_present_select_input_checked(x, present_id, window,
               XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY | XCB_PRESENT_EVENT_MASK_IDLE_NOTIFY), "select Present events");
    const int bad_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (bad_fd < 0)
        fail("open non-dmabuf for bad-descriptor test", bad_fd);
    const xcb_pixmap_t invalid = xcb_generate_id(x);
    xcb_generic_error_t *bad_dri3 = xcb_request_check(x, xcb_dri3_pixmap_from_buffers_checked(
        x, invalid, screen->root, 1, 64, 64, 256, 0, 0, 0, 0, 0, 0, 0,
        screen->root_depth, 32, 0, &bad_fd));
    if (!bad_dri3)
        fail("Xwayland accepted a non-dma-buf fd", 0);
    free(bad_dri3);
    xcheck(x, xcb_map_window_checked(x, window), "map Present window");
    struct timespec map_tick;
    if (clock_gettime(CLOCK_MONOTONIC, &map_tick))
        fail("start Present window visibility deadline", -errno);
    const uint64_t map_deadline_ms =
        (uint64_t)map_tick.tv_sec * 1000 + map_tick.tv_nsec / 1000000 + 5000;
    for (;;) {
        xcb_get_window_attributes_reply_t *mapped = xcb_get_window_attributes_reply(
            x, xcb_get_window_attributes(x, window), NULL);
        if (!mapped)
            fail("read Present window map state", xcb_connection_has_error(x));
        const uint8_t map_state = mapped->map_state;
        free(mapped);
        if (map_state == XCB_MAP_STATE_VIEWABLE) {
            printf("TEST Present window %ux%u map_state=%u\n", w, h, map_state);
            break;
        }
        if (clock_gettime(CLOCK_MONOTONIC, &map_tick))
            fail("sample Present window visibility deadline", -errno);
        if ((uint64_t)map_tick.tv_sec * 1000 + map_tick.tv_nsec / 1000000 >= map_deadline_ms)
            fail("Present window becomes viewable within five seconds", map_state);
        const struct timespec pause = { .tv_nsec = 10 * 1000 * 1000 };
        nanosleep(&pause, NULL);
    }

    /* Do not wait for a real OOM: a further 320 MiB cannot fit the opt-in
     * limit while either chain is live. The device must remain usable. */
    const VkExportMemoryAllocateInfo over_export = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .handleTypes = DMABUF };
    const VkMemoryAllocateInfo over_limit = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &over_export, .allocationSize = UINT64_C(320) << 20, .memoryTypeIndex = 0 };
    struct image images[8];
    for (uint32_t i = 0; i < 8; ++i)
        images[i] = create_image(venus, x, screen, w, h, formats[i / 4]);
    printf("PASS %ux%u allocated two overlapping four-image chains\n", w, h);
    puts("TEST require recoverable out-of-device-memory on an extra 320 MiB export");
    VkDeviceMemory refused;
    const VkResult over = vkAllocateMemory(device, &over_limit, NULL, &refused);
    if (over != VK_ERROR_OUT_OF_DEVICE_MEMORY)
        fail("overlapping chains cleanly refuse an over-budget allocation", over);
    puts("PASS over-budget export refused without losing the device");
    probe_unbound_memory(); /* An actual new PRIME export must still work. */
    for (uint32_t i = 0; i < 8; ++i) {
        verify(x, scratch, gc, &images[i], queue, pool, i + 1);
        present_and_wait_for_reuse(x, events, window, &images[i], i + 1, queue);
    }
    for (uint32_t i = 0; i < 8; ++i) {
        vkDestroyImage(device, images[i].vk, NULL);
        vkFreeMemory(device, images[i].mem, NULL);
        close(images[i].fd);
        xcb_copy_area(x, images[i].pixmap, scratch, gc, 0, 0, 0, 0, 1, 1);
        xcb_get_image_reply_t *pixel = xcb_get_image_reply(x, xcb_get_image(x, XCB_IMAGE_FORMAT_Z_PIXMAP,
                                                    scratch, 0, 0, 1, 1, UINT32_MAX), NULL);
        if (!green_pixel(pixel))
            fail("PRIME pixmap remains valid after destroying the Venus image", i);
        free(pixel);
        xcheck(x, xcb_free_pixmap_checked(x, images[i].pixmap), "free imported pixmap");
    }
    printf("PASS %ux%u PRIME -> VirGL writer fence, Present idle, exporter lifetime, 8 pixmaps\n", w, h);
    xcb_unregister_for_special_event(x, events);
    xcb_disconnect(x);
    vkDestroySemaphore(device, gate, NULL);
    vkDestroyCommandPool(device, pool, NULL);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(inst, NULL);
    return 0;
}
