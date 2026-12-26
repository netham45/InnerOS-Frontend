/* A Vulkan window's image has the layout gpud says it has.  The renderer makes the image from the guest's create info (vkr 0215) and tells OpenGL and the display that
 * it is in the display's tiles; RADV lays an image out by a modifier list it finds in the create info, whatever the tiling says.  So this test takes the create info
 * as the driver gets it: nothing of the guest's modifiers may be left in it, and a picture written through an image made from it must read back, pixel by pixel,
 * through an image over the same memory made as OpenGL's and the display's is.  The pixels tell the layouts apart only on a driver that has more than one: the host
 * model of the PS5's RADV (deps/mesa/build.py host-model).  Exits 77 when the loader or the ICD cannot be used.
 *   VK_ICD_FILENAMES=.../icd.json venus-window-tiles-test */
#define _GNU_SOURCE
#include "venus-wire.h"
#include "vkr_context.h"
#include "vkr_device.h"
#include "vkr_linear.h"
#include "vkr_physical_device.h"

#include <assert.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void retire(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id) { (void)ctx_id; (void)ring_idx; (void)fence_id; }

static bool submit(struct vkr_context *ctx, struct wire *w)
{
    const bool ok = vkr_context_submit_cmd(ctx, w->p, w->n);
    wire_reset(w);
    return ok && !vkr_context_get_fatal(ctx);
}

/* ---- a device of the test's own, whose images the CPU can write and read ---- */
#define FUNCTIONS(F) F(CreateImage) F(DestroyImage) F(GetImageMemoryRequirements) F(AllocateMemory) F(FreeMemory) F(BindImageMemory) \
    F(GetMemoryHostPointerPropertiesEXT) F(TransitionImageLayoutEXT) F(CopyMemoryToImageEXT) F(CopyImageToMemoryEXT)
static struct {
    VkDevice device;
#define F(name) PFN_vk##name name;
    FUNCTIONS(F)
#undef F
} vk;

static bool own_device(void)
{
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    const PFN_vkGetInstanceProcAddr get = lib ? (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr") : NULL;
    if (!get) return false;
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
    const VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance instance;
    if (((PFN_vkCreateInstance)get(NULL, "vkCreateInstance"))(&ici, NULL, &instance)) return false;
    VkPhysicalDevice phys;
    uint32_t count = 1;
    ((PFN_vkEnumeratePhysicalDevices)get(instance, "vkEnumeratePhysicalDevices"))(instance, &count, &phys);
    if (!count) return false;
    const float priority = 1;
    const VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority};
    VkPhysicalDeviceHostImageCopyFeaturesEXT copy = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES_EXT, .hostImageCopy = VK_TRUE};
    const char *const extensions[] = {VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME};
    const VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &copy, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
                                    .enabledExtensionCount = 2, .ppEnabledExtensionNames = extensions};
    if (((PFN_vkCreateDevice)get(instance, "vkCreateDevice"))(phys, &dci, NULL, &vk.device)) return false;
    const PFN_vkGetDeviceProcAddr proc = (PFN_vkGetDeviceProcAddr)get(instance, "vkGetDeviceProcAddr");
#define F(name) if (!(vk.name = (PFN_vk##name)proc(vk.device, "vk" #name))) return false;
    FUNCTIONS(F)
#undef F
    return true;
}

static void general(VkImage image)
{
    const VkHostImageLayoutTransitionInfoEXT to = {.sType = VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO_EXT, .image = image,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    assert(vk.TransitionImageLayoutEXT(vk.device, 1, &to) == VK_SUCCESS);
}

/* The pixels that are not where the reader looks for them. */
static uint64_t wrong_pixels(const VkImageCreateInfo *program)
{
    const uint32_t width = program->extent.width, height = program->extent.height;
    VkImageCreateInfo writer_info = *program;
    writer_info.usage |= VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT;
    VkExternalMemoryImageCreateInfo host = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
                                            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    const struct vkr_wsi_image_create_info scanout = {.sType = VKR_STRUCTURE_TYPE_WSI_IMAGE_CREATE_INFO_MESA, .pNext = &host, .scanout = true};
    /* Zink's screen buffer (Mesa 0014), and the compositor's image over the same memory */
    const VkImageCreateInfo reader_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &scanout, .flags = VK_IMAGE_CREATE_ALIAS_BIT,
        .imageType = VK_IMAGE_TYPE_2D, .format = program->format, .extent = program->extent, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT};
    VkImage writer, reader;
    assert(vk.CreateImage(vk.device, &writer_info, NULL, &writer) == VK_SUCCESS && vk.CreateImage(vk.device, &reader_info, NULL, &reader) == VK_SUCCESS);
    VkMemoryRequirements wreq, rreq;
    vk.GetImageMemoryRequirements(vk.device, writer, &wreq);
    vk.GetImageMemoryRequirements(vk.device, reader, &rreq);
    const size_t large = 2u << 20, bytes = ((wreq.size > rreq.size ? wreq.size : rreq.size) + large - 1) & ~(large - 1);
    void *const pages = aligned_alloc(large, bytes);
    uint32_t *const drawn = malloc((size_t)width * height * 4), *const seen = calloc((size_t)width * height, 4);
    assert(pages && drawn && seen);
    memset(pages, 0, bytes);
    VkMemoryHostPointerPropertiesEXT props = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    assert(vk.GetMemoryHostPointerPropertiesEXT(vk.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, pages, &props) == VK_SUCCESS);
    const uint32_t types = props.memoryTypeBits & wreq.memoryTypeBits & rreq.memoryTypeBits;
    assert(types);
    const VkImportMemoryHostPointerInfoEXT import = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = pages};
    const VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import, .allocationSize = bytes,
                                      .memoryTypeIndex = (uint32_t)__builtin_ctz(types)};
    VkDeviceMemory memory;
    assert(vk.AllocateMemory(vk.device, &mai, NULL, &memory) == VK_SUCCESS);
    assert(vk.BindImageMemory(vk.device, writer, memory, 0) == VK_SUCCESS && vk.BindImageMemory(vk.device, reader, memory, 0) == VK_SUCCESS);
    general(reader);
    general(writer);
    for (uint32_t i = 0; i < width * height; i++) drawn[i] = i * 2654435761u + 1;   /* every pixel its own value */
    const VkImageSubresourceLayers layers = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    const VkMemoryToImageCopyEXT in = {.sType = VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY_EXT, .pHostPointer = drawn, .imageSubresource = layers,
                                       .imageExtent = program->extent};
    const VkCopyMemoryToImageInfoEXT write = {.sType = VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO_EXT, .dstImage = writer,
                                              .dstImageLayout = VK_IMAGE_LAYOUT_GENERAL, .regionCount = 1, .pRegions = &in};
    assert(vk.CopyMemoryToImageEXT(vk.device, &write) == VK_SUCCESS);
    const VkImageToMemoryCopyEXT out = {.sType = VK_STRUCTURE_TYPE_IMAGE_TO_MEMORY_COPY_EXT, .pHostPointer = seen, .imageSubresource = layers,
                                        .imageExtent = program->extent};
    const VkCopyImageToMemoryInfoEXT read = {.sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_MEMORY_INFO_EXT, .srcImage = reader,
                                             .srcImageLayout = VK_IMAGE_LAYOUT_GENERAL, .regionCount = 1, .pRegions = &out};
    assert(vk.CopyImageToMemoryEXT(vk.device, &read) == VK_SUCCESS);
    uint64_t wrong = 0;
    for (uint32_t i = 0; i < width * height; i++) wrong += drawn[i] != seen[i];
    printf("venus-window-tiles: %ux%u: the program's image takes %llu bytes, the reader's %llu; wrong pixels: %llu of %u\n", width, height,
           (unsigned long long)wreq.size, (unsigned long long)rreq.size, (unsigned long long)wrong, width * height);
    vk.DestroyImage(vk.device, writer, NULL);
    vk.DestroyImage(vk.device, reader, NULL);
    vk.FreeMemory(vk.device, memory, NULL);
    free(pages);
    free(drawn);
    free(seen);
    return wrong;
}

/* ---- in the driver's place under the renderer ---- */
static PFN_vkCreateImage create_image;
static bool pixels;
static unsigned made, left_over;
static uint64_t wrong;

static VKAPI_ATTR VkResult VKAPI_CALL driver_create_image(VkDevice device, const VkImageCreateInfo *info, const VkAllocationCallbacks *alloc, VkImage *image)
{
    made++;
    assert(info->tiling == VK_IMAGE_TILING_OPTIMAL);
    for (const VkBaseInStructure *s = info->pNext; s; s = s->pNext)
        left_over += s->sType == VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT ||
                     s->sType == VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
    if (pixels) wrong += wrong_pixels(info);
    return create_image(device, info, alloc, image);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct vkr_context *ctx = vkr_context_create(300, retire, 5, "window");
    struct wire w = {0};
    struct wire_ids ids;
    wire_ids_init(&ids);
    wire_setup(&w, &ids);
    struct vkr_device *dev = ctx && submit(ctx, &w) ? (struct vkr_device *)vkr_context_get_object(ctx, ids.device) : NULL;
    if (!dev || !dev->physical_device->linear_memory_types) {
        puts("venus-window-tiles: SKIP (no Vulkan, or a driver that exports dma-bufs itself: PS5WL_NO_EXTERNAL_FD=true hides that)");
        return 77;
    }
    create_image = dev->proc_table.CreateImage;
    dev->proc_table.CreateImage = driver_create_image;
    pixels = own_device();
    if (!pixels) puts("venus-window-tiles: no pixel check: the driver has no VK_EXT_host_image_copy");
    static const uint32_t sizes[][2] = {{3840, 2160}, {1920, 1080}, {1000, 700}};
    static const uint32_t formats[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM};
    for (unsigned i = 0; i < 6; i++) {
        wire_window_image(&w, &ids, ids.guest_buffer, formats[i % 2], sizes[i / 2][0], sizes[i / 2][1]);
        assert(submit(ctx, &w) && vkr_context_get_object(ctx, ids.guest_buffer));
        wire_destroy_image(&w, &ids, ids.guest_buffer);
        assert(submit(ctx, &w));
    }
    printf("venus-window-tiles: %u images, %u of the guest's modifier structs reached the driver, %llu wrong pixels\n", made, left_over,
           (unsigned long long)wrong);
    assert(made == 6);
    vkr_context_destroy(ctx);
    wire_free(&w);
    return left_over || wrong ? 1 : 0;
}
