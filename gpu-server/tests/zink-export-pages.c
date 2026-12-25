/* A guest OpenGL program's screen buffer handed to the compositor: the texture's memory is guest pages, Zink exports the address the server mapped them at, and
 * the compositor's own VkDevice imports that as the exported VkImage and reads the pixels where they are.  Every pixel its own value, the next frame through the
 * same import, no export of a texture that is not a screen buffer, the image alive while the compositor holds it, the pages unmapped at the end.
 * Vulkan is lavapipe and OpenGL is Zink on it.  Exits 77 when one of them cannot be used. */
#define _GNU_SOURCE
#include "guest-pages-gl.h"

#include <epoxy/egl.h>
#include <GL/mesa_glinterop.h>
#include <vulkan/vulkan.h>

#define W 1920u
#define H 1080u
enum { SCREEN = 30, PLAIN = 31, SOURCE = 32, THROWAWAY = 33, SURFACE = 1 };

/* in RADV's place (Mesa 0194): the one piece of physical memory behind an allocation, when there is one */
static bool one_piece;
__attribute__((visibility("default"))) int ps5wl_radv_memory_direct(VkDeviceMemory memory, uint64_t *physical, uint64_t *size)
{
    assert(memory);
    if (!one_piece) return -1;
    *physical = UINT64_C(0x120000000);
    *size = 10 * MIB;
    return 0;
}

/* what Zink answers (Mesa 0014, 0205; gpud's vtest.c reads the same) */
struct scanout_export {
    uint32_t words[23];
    void *ticket;
};
#define STORAGE_WINDOW 8u       /* words 0..3: the mapping's address and bytes */

static bool export_texture(uint32_t id, struct scanout_export *out)
{
    struct virgl_renderer_resource_info info = {0};
    assert(virgl_renderer_resource_get_info((int)id, &info) == 0 && info.tex_id);
    *out = (struct scanout_export){0};
    struct mesa_glinterop_export_in in = {.version = MESA_GLINTEROP_EXPORT_IN_VERSION, .target = 0x0de1 /* GL_TEXTURE_2D */, .obj = info.tex_id,
                                          .access = MESA_GLINTEROP_ACCESS_READ_ONLY, .out_driver_data_size = sizeof(*out), .out_driver_data = out};
    struct mesa_glinterop_export_out result = {.version = MESA_GLINTEROP_EXPORT_OUT_VERSION};
    int (*entry)(EGLDisplay, EGLContext, struct mesa_glinterop_export_in *, struct mesa_glinterop_export_out *) =
        (int (*)(EGLDisplay, EGLContext, struct mesa_glinterop_export_in *, struct mesa_glinterop_export_out *))dlsym(RTLD_DEFAULT, "MesaGLInteropEGLExportObject");
    assert(entry);
    virgl_renderer_force_ctx_0();
    assert(entry(eglGetCurrentDisplay(), eglGetCurrentContext(), &in, &result) == MESA_GLINTEROP_SUCCESS && result.out_driver_data_written == sizeof(*out));
    return out->ticket != NULL;
}

static void probe_ready(void *data) { (void)data; gpud_guest_probe_begin(); }
static void storage_ready(void *map) { gpud_guest_storage_begin(gpud_guest_map_va(map), gpud_guest_map_bytes(map)); }

/* ---- the compositor ---- */
static struct {
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    VkQueue queue;
    VkCommandPool pool;
    VkCommandBuffer cb;
    VkBuffer buffer;
    VkDeviceMemory buffer_memory;
    uint32_t *pixels;
    VkImage image;
    VkDeviceMemory memory;
} vk;
#define CALLS(X) X(CreateInstance) X(EnumeratePhysicalDevices) X(CreateDevice) X(GetDeviceQueue) X(CreateCommandPool) X(AllocateCommandBuffers) X(CreateBuffer) \
    X(GetBufferMemoryRequirements) X(GetPhysicalDeviceMemoryProperties) X(AllocateMemory) X(BindBufferMemory) X(MapMemory) X(CreateImage) X(GetImageMemoryRequirements) \
    X(BindImageMemory) X(BeginCommandBuffer) X(CmdPipelineBarrier) X(CmdCopyImageToBuffer) X(EndCommandBuffer) X(QueueSubmit) X(QueueWaitIdle) X(DestroyImage) \
    X(FreeMemory) X(DestroyBuffer) X(DestroyCommandPool) X(DestroyDevice) X(DestroyInstance) X(GetInstanceProcAddr)
#define DECLARE(name) static PFN_vk##name name;
CALLS(DECLARE)
static PFN_vkGetMemoryHostPointerPropertiesEXT GetMemoryHostPointerProperties;
#define OK(call) assert((call) == VK_SUCCESS)

static bool vulkan_start(void)
{
    void *const library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!library) return false;
#define RESOLVE(name) name = (PFN_vk##name)dlsym(library, "vk" #name); assert(name);
    CALLS(RESOLVE)
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
    const VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    uint32_t one = 1;
    if (CreateInstance(&ici, NULL, &vk.instance) || EnumeratePhysicalDevices(vk.instance, &one, &vk.physical) < 0 || !one) return false;
    const float priority = 1;
    const VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority};
    const char *const extension = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    const VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
                                    .enabledExtensionCount = 1, .ppEnabledExtensionNames = &extension};
    if (CreateDevice(vk.physical, &dci, NULL, &vk.device)) return false;
    GetMemoryHostPointerProperties = (PFN_vkGetMemoryHostPointerPropertiesEXT)GetInstanceProcAddr(vk.instance, "vkGetMemoryHostPointerPropertiesEXT");
    assert(GetMemoryHostPointerProperties);
    GetDeviceQueue(vk.device, 0, 0, &vk.queue);
    const VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    OK(CreateCommandPool(vk.device, &pci, NULL, &vk.pool));
    const VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk.pool, .commandBufferCount = 1};
    OK(AllocateCommandBuffers(vk.device, &cai, &vk.cb));
    const VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = W * H * 4, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    OK(CreateBuffer(vk.device, &bci, NULL, &vk.buffer));
    VkMemoryRequirements need;
    GetBufferMemoryRequirements(vk.device, vk.buffer, &need);
    VkPhysicalDeviceMemoryProperties types;
    GetPhysicalDeviceMemoryProperties(vk.physical, &types);
    const VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = 0;
    while (!(need.memoryTypeBits >> type & 1) || (types.memoryTypes[type].propertyFlags & wanted) != wanted) assert(++type < types.memoryTypeCount);
    const VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size, .memoryTypeIndex = type};
    OK(AllocateMemory(vk.device, &mai, NULL, &vk.buffer_memory));
    OK(BindBufferMemory(vk.device, vk.buffer, vk.buffer_memory, 0));
    OK(MapMemory(vk.device, vk.buffer_memory, 0, VK_WHOLE_SIZE, 0, (void **)&vk.pixels));
    return true;
}

/* the exported VkImageCreateInfo over the exported address, as compositor/src/backend/ps5/zc_scanout.c imports it */
static void vulkan_import(const uint32_t d[23])
{
    void *const at = (void *)(uintptr_t)((uint64_t)d[1] << 32 | d[0]);
    const uint64_t bytes = (uint64_t)d[3] << 32 | d[2];
    const VkExternalMemoryImageCreateInfo external = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
                                                      .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    const VkImageCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &external, .flags = d[13], .imageType = VK_IMAGE_TYPE_2D,
                                    .format = (VkFormat)d[11], .extent = {d[5], d[6], d[7]}, .mipLevels = d[8], .arrayLayers = d[9],
                                    .samples = (VkSampleCountFlagBits)d[10], .tiling = (VkImageTiling)d[14], .usage = d[12]};
    OK(CreateImage(vk.device, &info, NULL, &vk.image));
    VkMemoryRequirements need;
    GetImageMemoryRequirements(vk.device, vk.image, &need);
    VkMemoryHostPointerPropertiesEXT host = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    OK(GetMemoryHostPointerProperties(vk.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, at, &host));
    assert(need.size <= bytes && (uintptr_t)at % need.alignment == 0 && (need.memoryTypeBits & host.memoryTypeBits));
    const VkMemoryDedicatedAllocateInfo dedicated = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = vk.image};
    const VkImportMemoryHostPointerInfoEXT import = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, .pNext = &dedicated,
                                                     .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = at};
    const VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import, .allocationSize = bytes,
                                      .memoryTypeIndex = (uint32_t)__builtin_ctz(need.memoryTypeBits & host.memoryTypeBits)};
    OK(AllocateMemory(vk.device, &mai, NULL, &vk.memory));
    OK(BindImageMemory(vk.device, vk.image, vk.memory, 0));
}

static uint32_t pattern(uint32_t x, uint32_t y) { return 0xffu << 24 | (x & 255) << 16 | (y & 255) << 8 | x >> 8 | (y >> 8) << 4; }   /* A, R, G, B */

/* every pixel of the imported image is `flat`, or the pattern */
static void vulkan_reads(uint32_t format, const uint32_t *flat)
{
    memset(vk.pixels, 0xcc, W * H * 4);
    const VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    OK(BeginCommandBuffer(vk.cb, &bi));
    const VkImageMemoryBarrier take = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                                       .oldLayout = VK_IMAGE_LAYOUT_GENERAL, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
                                       .image = vk.image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    CmdPipelineBarrier(vk.cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &take);
    const VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {W, H, 1}};
    CmdCopyImageToBuffer(vk.cb, vk.image, VK_IMAGE_LAYOUT_GENERAL, vk.buffer, 1, &region);
    OK(EndCommandBuffer(vk.cb));
    const VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &vk.cb};
    OK(QueueSubmit(vk.queue, 1, &si, VK_NULL_HANDLE));
    OK(QueueWaitIdle(vk.queue));
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) {
            uint32_t got = vk.pixels[y * W + x];
            if (format == VK_FORMAT_R8G8B8A8_UNORM) got = (got & 0xff00ff00u) | (got & 255) << 16 | (got >> 16 & 255);
            const uint32_t want = flat ? *flat : pattern(x, y);
            if ((got ^ want) & 0xffffffu) {
                printf("zink-export-pages: pixel %u,%u: %08x, want %08x\n", x, y, got, want);
                abort();
            }
        }
}

static void clear(float r, float g, float b)
{
    GL_CMD(VIRGL_CCMD_SET_FRAMEBUFFER_STATE, 0, 1, 0, SURFACE);
    GL_CMD(VIRGL_CCMD_CLEAR, 0, 4, f32(r), f32(g), f32(b), f32(1), 0, 0, 0);
    gl_run();
}

int main(void)
{
    if (!guest_pages_gl_start() || !vulkan_start()) {
        puts("zink-export-pages: SKIP (no OpenGL or no Vulkan)");
        return 77;
    }
    void (*const drop_ticket)(void *) = (void (*)(void *))dlsym(RTLD_DEFAULT, "ps5wl_mesa_scanout_release");
    assert(drop_ticket);
    assert(virgl_renderer_context_create(GL_CTX, 6, "screen") == 0);

    /* the size the driver wants for a screen buffer, then the texture on that many guest pages, in two pieces (gpud's SIZE_3D and CREATE_GLOBAL_STORAGE) */
    struct virgl_renderer_resource_create_args args = {
        .handle = THROWAWAY, .target = 2, .format = VIRGL_FORMAT_B8G8R8X8_UNORM, .bind = VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW | VIRGL_BIND_SCANOUT,
        .width = W, .height = H, .depth = 1, .array_size = 1,
    };
    struct pipe_resource *pipe;
    uint64_t bytes, alignment;
    gpud_guest_scanout_scope(true);
    int rc = virgl_renderer_prepare_resource(&args, probe_ready, NULL, NULL, &pipe);
    gpud_guest_scanout_scope(false);
    assert(gpud_guest_probe_end(&bytes, &alignment) && bytes >= W * H * 4);
    if (!rc) {
        assert(virgl_renderer_publish_resource(THROWAWAY, pipe) == 0);
        virgl_renderer_resource_unref(THROWAWAY);
    }
    const uint64_t length = (bytes + GPUD_GUEST_PAGE - 1) & ~(GPUD_GUEST_PAGE - 1);
    const struct gpud_guest_run runs[2] = {{64 * MIB, 2 * MIB}, {16 * MIB, length - 2 * MIB}};
    struct gpud_guest_map *map;
    assert(gpud_guest_map_create(runs, 2, true, &map) == 0);
    gpud_guest_map_observe(map);
    args.handle = SCREEN;
    gpud_guest_scanout_scope(true);
    rc = virgl_renderer_prepare_resource(&args, storage_ready, map, NULL, &pipe);
    gpud_guest_scanout_scope(false);
    assert(gpud_guest_storage_end() && rc == 0 && virgl_renderer_publish_resource(SCREEN, pipe) == 0);
    virgl_renderer_ctx_attach_resource(GL_CTX, SCREEN);
    GL_CMD(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SURFACE, SURFACE, SCREEN, VIRGL_FORMAT_B8G8R8X8_UNORM, 0, 0);
    clear(1, 0, 0);

    /* its pages in one piece of physical memory: named by that; in several: by their address here */
    struct scanout_export export;
    one_piece = true;
    assert(export_texture(SCREEN, &export) && export.words[22] == 1 && export.words[0] == 0x20000000u && export.words[1] == 1 && export.words[2] == 10 * MIB);
    drop_ticket(export.ticket);
    one_piece = false;
    assert(export_texture(SCREEN, &export) && export.words[22] == STORAGE_WINDOW);
    const uint32_t *const d = export.words;
    assert(((uint64_t)d[1] << 32 | d[0]) == (uintptr_t)gpud_guest_map_va(map) && ((uint64_t)d[3] << 32 | d[2]) == length);
    assert(d[5] == W && d[6] == H && d[14] == VK_IMAGE_TILING_OPTIMAL && (d[11] == VK_FORMAT_R8G8B8A8_UNORM || d[11] == VK_FORMAT_B8G8R8A8_UNORM));
    vulkan_import(d);
    vulkan_reads(d[11], &(uint32_t){0xff0000u});
    puts("ok   the compositor reads the frame from the guest's pages");

    clear(0, 0, 1);
    vulkan_reads(d[11], &(uint32_t){0x0000ffu});
    uint32_t *const source = malloc(W * H * 4);
    assert(source);
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) source[y * W + x] = pattern(x, y);
    gl_resource(SOURCE, 2, VIRGL_FORMAT_B8G8R8X8_UNORM, VIRGL_BIND_SAMPLER_VIEW, W, H);
    gl_transfer(SOURCE, W, H, source, true);
    GL_CMD(VIRGL_CCMD_RESOURCE_COPY_REGION, 0, SCREEN, 0, 0, 0, 0, SOURCE, 0, 0, 0, 0, W, H, 1);
    gl_run();
    vulkan_reads(d[11], NULL);
    puts("ok   the next frames show through the same import, each pixel in its place");

    /* a texture nobody asked to show is not handed out */
    struct scanout_export refused;
    gl_resource(PLAIN, 2, VIRGL_FORMAT_B8G8R8A8_UNORM, VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW, W, H);
    assert(!export_texture(PLAIN, &refused) && refused.words[1]);
    gl_drop(PLAIN);
    puts("ok   a texture that is not a screen buffer is refused");

    /* the program closes its buffer; the compositor still shows it, then lets go */
    gl_drop(SOURCE);
    gl_drop(SCREEN);
    virgl_renderer_context_destroy(GL_CTX);
    vulkan_reads(d[11], NULL);
    DestroyImage(vk.device, vk.image, NULL);
    FreeMemory(vk.device, vk.memory, NULL);
    drop_ticket(export.ticket);
    assert(gpud_guest_map_drop(map) == 0 && gpud_guest_map_state(map) == GPUD_GUEST_UNMAPPED);
    gpud_guest_map_unobserve(map);
    DestroyBuffer(vk.device, vk.buffer, NULL);
    FreeMemory(vk.device, vk.buffer_memory, NULL);
    DestroyCommandPool(vk.device, vk.pool, NULL);
    DestroyDevice(vk.device, NULL);
    DestroyInstance(vk.instance, NULL);
    virgl_renderer_cleanup(NULL);
    free(source);
    puts("zink-export-pages: PASS");
    return 0;
}
