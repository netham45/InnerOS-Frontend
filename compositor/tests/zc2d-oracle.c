/* E3: can RADV (the compositor's GPU) read and write guest-RAM pages that the
 * core maps back-to-back through RAMMAP, with NO copy? This decides whether a
 * 2D (dumb) scanout can be presented zero-copy: the guest CPU writes pixels
 * into scattered 16 KiB-aligned runs of guest RAM (our guest kernel allocates
 * dumb BOs as such runs), the core exports the runs, gpud maps them back to
 * back and the compositor samples that window as a LINEAR image.
 *
 * Fixture (Ps5Core, no BOOT, no guest): resident core + this process attached
 * and bound; three physically NON-adjacent direct-memory runs are DONATED;
 * the window is a real direct-memory vm entry (so Sony vm_map based GPU
 * grants see it) whose pages the core swaps for the donated frames with
 * RAMMAP MAP flags WRITE|DONATED into a reserved window (no REPLACE: strict MAP); RADV then imports the window as host
 * memory behind a LINEAR 1920x1080 B8G8R8A8 image and
 *   (1) the CPU fills every pixel through the window,
 *   (2) the GPU copies the image to a buffer (GPU READ of all three runs,
 *       including the last pixel) and the CPU compares,
 *   (3) the GPU clears the image (GPU WRITE) and the CPU verifies every pixel
 *       through the window.
 * It also logs the image's rowPitch against the guest stride (7680).
 * Exit goes through the compositor's ps5_process_exit. */
#define _POSIX_C_SOURCE 200809L
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
extern int sceKernelReserveVirtualRange(void **address, size_t length, int flags, size_t alignment);
#include "ps5.h"
#include "ps5log.h"
#include <ps5/kernel.h>
#include "ps5wl_gpu_budget.h"
#include "ml_lib.h"
#include "lkl_core_abi.h"

extern PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance, const char *);
int ps5wl_core_ctl(unsigned op, void *args);
/* safety.c's watchdog reaches the session's boot halt; this fixture has no guest. */
int ps5wl_session_halt_boot_once(void) { return 0; }

#define LOG(...) ps5log(__VA_ARGS__)
#define W 1920u
#define H 1080u
#define GUEST_STRIDE 7680u
#define MIB (1024u * 1024u)
#define GROUP 16384u
#define CORE_ARG_MAGIC 0x3145524f434c4b4cULL
#define STAGE_CONTROL 5u
#define STAGE_FLAG_ATTACH 0x80u
#define STAGE_FLAG_BIND 0x100u
#define DMEM_TYPE_CPU 12
#define PROT_CPU_RW 0x03
#define LOGPORT 9651
#define WINDOW_FLAGS 0u
#define WINDOW_NAME "untouched-window"

int32_t sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t *);
int32_t sceKernelReleaseDirectMemory(int64_t, size_t);
int32_t sceKernelMapDirectMemory(void **, size_t, int, int, int64_t, size_t);
int64_t sceKernelGetDirectMemorySize(void);
int32_t sceKernelAvailableDirectMemorySize(int64_t, int64_t, size_t, int64_t *, size_t *);
int32_t sceKernelMunmap(void *, size_t);
int32_t sceKernelMprotect(void *, size_t, int);
#define PROT_CPU_GPU_RW 0x33
#define MAP_FIXED_SDK 0x10

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; LOG("E3 FAIL: " __VA_ARGS__); } \
    else LOG("E3 ok: " __VA_ARGS__); } while (0)

struct chunk { int64_t phys; size_t len; void *va; bool allocated, mapped; };
static struct chunk run[3], gap[2], window;
static const size_t run_len[3] = {2u * MIB, 4u * MIB, 2u * MIB};

static int chunk_alloc(struct chunk *c, size_t len, bool map) {
    c->len = len;
    int rc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), len, 2u * MIB,
                                           DMEM_TYPE_CPU, &c->phys);
    if (rc) return rc;
    c->allocated = true;
    if (!map) return 0;
    rc = sceKernelMapDirectMemory(&c->va, len, PROT_CPU_RW, 0, c->phys, 2u * MIB);
    if (!rc) c->mapped = true;
    return rc;
}
static void chunk_free(struct chunk *c) {
    if (c->mapped) {
        int rc = sceKernelMunmap(c->va, c->len);
        LOG("E3 unmap va=%p len=%zu rc=%#x", c->va, c->len, rc);
        if (rc) return; /* never release pages a mapping may still reference */
        c->mapped = false;
    }
    if (c->allocated) {
        int rc = sceKernelReleaseDirectMemory(c->phys, c->len);
        LOG("E3 release phys=%#llx len=%zu rc=%#x", (unsigned long long)c->phys, c->len, rc);
        if (!rc) c->allocated = false;
    }
}

/* LKL_RAM_PROBE (read-only): how the caller's own VA is mapped: lvl 12 = 4 KiB
 * PTEs, 21 = 2 MiB leaf, 30 = 1 GiB leaf, 0 = unmapped; pte = the raw entry
 * (cache bits PWT/PCD/PAT, managed 0x400, NX); phys = the frame it maps. */
static void probe(const char *tag, void *const *vas, unsigned n) {
    struct lkl_ctl_ram_args a;
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAM_PROBE;
    a.count = n;
    for (unsigned i = 0; i < n; i++) a.ext[i].va = (uint64_t)(uintptr_t)vas[i];
    int rc = ps5wl_core_ctl(LKL_CTL_RAM, &a);
    LOG("E3 PROBE %s rc=%d", tag, rc);
    if (rc) return;
    for (unsigned i = 0; i < n; i++)
        LOG("E3 PROBE %s[%u] va=%p lvl=%u pte=%#llx phys=%#llx", tag, i, vas[i], a.lvl[i],
            (unsigned long long)a.pte[i], (unsigned long long)a.ext[i].len);
}

static uint32_t pattern(size_t pixel) { return 0xff000000u | (uint32_t)(pixel * 2654435761u >> 8); }

#define LOADVK(name) PFN_vk##name p##name = (PFN_vk##name)get(instance, "vk" #name); \
    if (!p##name) { LOG("E3 missing vk%s", #name); goto vk_done; }
#define VK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { LOG("E3 %s: VkResult=%d", #call, r_); goto vk_done; } } while (0)

/* The GPU part. Returns 0 on PASS. `window_va` is the RAMMAP window (S bytes). */
static int gpu_test(uint8_t *window_va, size_t window_len) {
    int result = 1;
    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory image_memory = VK_NULL_HANDLE, buffer_memory = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    PFN_vkGetInstanceProcAddr get = vk_icdGetInstanceProcAddr;
    PFN_vkDestroyInstance destroy_instance = NULL;
    PFN_vkDestroyDevice destroy_device = NULL;
    PFN_vkDestroyImage destroy_image = NULL;
    PFN_vkDestroyBuffer destroy_buffer = NULL;
    PFN_vkFreeMemory free_memory = NULL;
    PFN_vkDestroyCommandPool destroy_pool = NULL;
    void *mapped_buffer = NULL;
    PFN_vkUnmapMemory unmap_memory = NULL;

    LOADVK(CreateInstance);
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "ps5wl-E3", .apiVersion = VK_API_VERSION_1_4};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VK(pCreateInstance(&ici, NULL, &instance));
    destroy_instance = (PFN_vkDestroyInstance)get(instance, "vkDestroyInstance");
    LOADVK(EnumeratePhysicalDevices);
    LOADVK(GetPhysicalDeviceProperties2);
    LOADVK(GetPhysicalDeviceQueueFamilyProperties);
    LOADVK(GetPhysicalDeviceMemoryProperties);
    LOADVK(CreateDevice);
    VkPhysicalDevice physical;
    uint32_t count = 1;
    VK(pEnumeratePhysicalDevices(instance, &count, &physical));
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 pp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &hp};
    pGetPhysicalDeviceProperties2(physical, &pp);
    LOG("E3 device=%s host_alignment=%llu", pp.properties.deviceName,
        (unsigned long long)hp.minImportedHostPointerAlignment);
    uint32_t families = 0;
    pGetPhysicalDeviceQueueFamilyProperties(physical, &families, NULL);
    VkQueueFamilyProperties *qp = calloc(families, sizeof(*qp));
    if (!qp) goto vk_done;
    pGetPhysicalDeviceQueueFamilyProperties(physical, &families, qp);
    uint32_t family = 0;
    while (family < families && !(qp[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++family;
    free(qp);
    if (family == families) goto vk_done;
    float priority = 1;
    VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const char *extensions[] = {VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME};
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci, .enabledExtensionCount = 1, .ppEnabledExtensionNames = extensions};
    VK(pCreateDevice(physical, &dci, NULL, &device));
    destroy_device = (PFN_vkDestroyDevice)get(instance, "vkDestroyDevice");
    LOADVK(CreateImage); LOADVK(DestroyImage); LOADVK(GetImageMemoryRequirements);
    LOADVK(GetImageSubresourceLayout); LOADVK(GetMemoryHostPointerPropertiesEXT);
    LOADVK(AllocateMemory); LOADVK(FreeMemory); LOADVK(BindImageMemory); LOADVK(BindBufferMemory);
    LOADVK(CreateBuffer); LOADVK(DestroyBuffer); LOADVK(GetBufferMemoryRequirements);
    LOADVK(MapMemory); LOADVK(UnmapMemory);
    LOADVK(CreateCommandPool); LOADVK(DestroyCommandPool); LOADVK(AllocateCommandBuffers);
    LOADVK(BeginCommandBuffer); LOADVK(EndCommandBuffer); LOADVK(CmdPipelineBarrier);
    LOADVK(CmdCopyImageToBuffer); LOADVK(CmdClearColorImage);
    LOADVK(GetDeviceQueue); LOADVK(QueueSubmit); LOADVK(QueueWaitIdle);
    destroy_image = pDestroyImage; destroy_buffer = pDestroyBuffer; free_memory = pFreeMemory;
    destroy_pool = pDestroyCommandPool; unmap_memory = pUnmapMemory;

    VkExternalMemoryImageCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkImageCreateInfo image_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &external,
        .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = {W, H, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_LINEAR,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED};
    VK(pCreateImage(device, &image_info, NULL, &image));
    VkMemoryRequirements req;
    pGetImageMemoryRequirements(device, image, &req);
    VkImageSubresource sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout layout;
    pGetImageSubresourceLayout(device, image, &sub, &layout);
    LOG("E3 LINEAR image: size=%llu alignment=%llu rowPitch=%llu offset=%llu (guest dumb stride %u: %s)",
        (unsigned long long)req.size, (unsigned long long)req.alignment,
        (unsigned long long)layout.rowPitch, (unsigned long long)layout.offset, GUEST_STRIDE,
        layout.rowPitch == GUEST_STRIDE ? "MATCH" : "DIFFERENT: a guest stride that is not the RADV pitch cannot alias");
    CHECK(req.size <= window_len && layout.offset == 0, "image fits the window (size=%llu window=%zu)",
          (unsigned long long)req.size, window_len);
    if (req.size > window_len) goto vk_done;
    const size_t pitch = (size_t)layout.rowPitch;
    VkMemoryHostPointerPropertiesEXT host_props = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    VK(pGetMemoryHostPointerPropertiesEXT(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                         window_va, &host_props));
    uint32_t bits = req.memoryTypeBits & host_props.memoryTypeBits;
    LOG("E3 host-pointer memory types image=%#x window=%#x", req.memoryTypeBits, host_props.memoryTypeBits);
    if (!bits) goto vk_done;
    VkImportMemoryHostPointerInfoEXT import = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = window_va};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import,
        .allocationSize = window_len, .memoryTypeIndex = (uint32_t)__builtin_ctz(bits)};
    VK(pAllocateMemory(device, &ai, NULL, &image_memory));
    VK(pBindImageMemory(device, image, image_memory, 0));
    CHECK(true, "RADV imported the RAMMAP window as host memory behind a LINEAR image (GPU grant accepted)");

    /* (1) CPU fills every pixel through the window, rows at the image's pitch. */
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W; x++)
            ((uint32_t *)(window_va + (size_t)y * pitch))[x] = pattern((size_t)y * W + x);

    /* A staging buffer in ordinary RADV memory receives the GPU's copy. */
    const size_t buffer_bytes = (size_t)W * H * 4;
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = buffer_bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VK(pCreateBuffer(device, &bci, NULL, &buffer));
    VkMemoryRequirements breq;
    pGetBufferMemoryRequirements(device, buffer, &breq);
    VkPhysicalDeviceMemoryProperties mp;
    pGetPhysicalDeviceMemoryProperties(physical, &mp);
    uint32_t btype = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((breq.memoryTypeBits & (1u << i)) &&
            (mp.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) { btype = i; break; }
    if (btype == UINT32_MAX) { LOG("E3 no host-visible coherent buffer memory type"); goto vk_done; }
    VkMemoryAllocateInfo bai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = breq.size,
        .memoryTypeIndex = btype};
    VK(pAllocateMemory(device, &bai, NULL, &buffer_memory));
    VK(pBindBufferMemory(device, buffer, buffer_memory, 0));
    VK(pMapMemory(device, buffer_memory, 0, VK_WHOLE_SIZE, 0, &mapped_buffer));
    memset(mapped_buffer, 0xcc, buffer_bytes);

    VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family};
    VK(pCreateCommandPool(device, &pci, NULL, &pool));
    VkCommandBufferAllocateInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer cb;
    VK(pAllocateCommandBuffers(device, &cbi, &cb));
    VkQueue queue;
    pGetDeviceQueue(device, family, 0, &queue);
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    /* (2) GPU READ: PREINITIALIZED -> TRANSFER_SRC keeps the CPU's contents. */
    VK(pBeginCommandBuffer(cb, &begin));
    VkImageMemoryBarrier to_src = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_PREINITIALIZED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = range};
    pCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_src);
    VkBufferImageCopy copy = {.bufferRowLength = W, .bufferImageHeight = H,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {W, H, 1}};
    pCmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
    VK(pEndCommandBuffer(cb));
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    VK(pQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
    VK(pQueueWaitIdle(queue));
    size_t bad = 0, last_bad = 0;
    const uint32_t *got = mapped_buffer;
    for (size_t i = 0; i < (size_t)W * H; i++)
        if (got[i] != pattern(i)) {
            if (bad < 4) LOG("E3 GPU read mismatch pixel=%zu (x=%zu y=%zu) expected=%08x got=%08x",
                             i, i % W, i / W, pattern(i), got[i]);
            bad++;
            last_bad = i;
        }
    LOG("E3 GPU read of the window: pixels=%u mismatches=%zu last_mismatch=%zu last_pixel=%u",
        W * H, bad, last_bad, W * H - 1);
    CHECK(bad == 0, "the GPU read every pixel the CPU wrote through the window, across all three runs");

    /* (3) GPU WRITE: clear the image, verify every pixel through the window. */
    VK(pBeginCommandBuffer(cb, &begin));
    VkImageMemoryBarrier to_dst = to_src;
    to_dst.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_dst.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    pCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_dst);
    VkClearColorValue clear = {.float32 = {0.0f, 0.0f, 1.0f, 1.0f}}; /* B8G8R8A8: 0xff0000ff */
    pCmdClearColorImage(cb, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
    VK(pEndCommandBuffer(cb));
    VK(pQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
    VK(pQueueWaitIdle(queue));
    size_t wbad = 0;
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W; x++) {
            uint32_t v = ((volatile uint32_t *)(window_va + (size_t)y * pitch))[x];
            if (v != 0xff0000ffu) {
                if (wbad < 4) LOG("E3 GPU write mismatch x=%u y=%u got=%08x", x, y, v);
                wbad++;
            }
        }
    LOG("E3 GPU write seen through the window: pixels=%u mismatches=%zu", W * H, wbad);
    CHECK(wbad == 0, "the GPU's clear landed in the donated frames of all three runs (CPU reads the window)");
    result = failures != 0;
vk_done:
    if (device) {
        PFN_vkDeviceWaitIdle wait = (PFN_vkDeviceWaitIdle)get(instance, "vkDeviceWaitIdle");
        if (wait) wait(device);
    }
    if (pool && destroy_pool) destroy_pool(device, pool, NULL);
    if (mapped_buffer && unmap_memory) unmap_memory(device, buffer_memory);
    if (buffer && destroy_buffer) destroy_buffer(device, buffer, NULL);
    if (buffer_memory && free_memory) free_memory(device, buffer_memory, NULL);
    if (image && destroy_image) destroy_image(device, image, NULL);
    if (image_memory && free_memory) free_memory(device, image_memory, NULL);
    if (device && destroy_device) destroy_device(device, NULL);
    if (instance && destroy_instance) destroy_instance(instance, NULL);
    return result;
}

int main(void) {
    if (ps5log_init("ps5wl-zc2d", LOGPORT)) { ps5_safety_identify(); ps5_process_exit(1); }
    LOG("E3 main entered pid=%d logport=%d", getpid(), LOGPORT);
    struct ps5_app_info app_info = {0};
    int app_info_rc = sceKernelGetAppInfo(getpid(), &app_info);
    int running_app = sceSystemServiceGetAppIdOfRunningBigApp();
    ps5_safety_identify();
    if (app_info_rc || running_app <= 0 || app_info.app_id != (uint32_t)running_app) {
        LOG("E3 refuses non-foreground process"); ps5log_flush_wait(1000); ps5_process_exit(1);
    }
    if (ps5log_wait_client(5000)) {
        LOG("E3 no prearmed collector in 5 s"); ps5log_flush_wait(1000); ps5_process_exit(1);
    }
    int64_t pool_end = sceKernelGetDirectMemorySize(), free_start = 0;
    size_t direct_free = 0;
    int free_rc = pool_end <= 0 ? -EINVAL : sceKernelAvailableDirectMemorySize(0, pool_end, 0x4000, &free_start, &direct_free);
    if (free_rc || ps5wl_gpu_budget_configure(UINT64_C(409) << 20, direct_free, UINT64_C(512) << 20)) {
        LOG("E3 native GPU budget refused"); ps5log_flush_wait(1000); ps5_process_exit(1);
    }

    bool attached = false, bound = false, donated = false, mapped_window = false, anon_window = false;
    int rc = ml_attach();
    CHECK(rc == 0, "ml_attach rc=%d", rc);
    if (rc) goto done;
    attached = true;
    {
        uint64_t rdx = 0;
        unsigned char carry = 0;
        ml_dispatch(2, (uint64_t)KERNEL_ADDRESS_TEXT_BASE,
                    STAGE_CONTROL | ((uint64_t)(STAGE_FLAG_ATTACH | STAGE_FLAG_BIND) << 20),
                    (uint64_t)KERNEL_ADDRESS_DATA_BASE, (uint64_t)getpid(), CORE_ARG_MAGIC, &rdx, &carry);
        bound = !carry && (rdx >> 48) == 0x5035 && !(rdx & 0xffffff);
        CHECK(bound, "core attached and bound (rdx=%#llx carry=%u)", (unsigned long long)rdx, carry);
    }
    if (!bound) goto done;

    /* Three runs separated by guard allocations so they are physically non-adjacent. */
    int ar = chunk_alloc(&run[0], run_len[0], true);
    if (!ar) ar = chunk_alloc(&gap[0], 2u * MIB, false);
    if (!ar) ar = chunk_alloc(&run[1], run_len[1], true);
    if (!ar) ar = chunk_alloc(&gap[1], 2u * MIB, false);
    if (!ar) ar = chunk_alloc(&run[2], run_len[2], true);
    CHECK(!ar, "direct memory allocated (rc=%#x)", ar);
    if (ar) goto done;
    for (unsigned i = 0; i < 3; i++)
        LOG("E3 run%u phys=%#llx len=%zu va=%p", i, (unsigned long long)run[i].phys, run[i].len, run[i].va);
    CHECK(run[1].phys != run[0].phys + (int64_t)run[0].len && run[2].phys != run[1].phys + (int64_t)run[1].len,
          "runs are physically non-adjacent");

    {
        void *vas[3] = {run[0].va, run[1].va, run[2].va};
        probe("original-direct-memory-view", vas, 3);
    }
    struct lkl_ctl_ram_args ram;
    memset(&ram, 0, sizeof(ram));
    ram.size = sizeof(ram);
    ram.cmd = LKL_RAM_DONATE;
    ram.count = 3;
    ram.flags = LKL_RAM_F_KLEAVES;
    for (unsigned i = 0; i < 3; i++) ram.ext[i] = (struct lkl_ram_extent){(uint64_t)(uintptr_t)run[i].va, run[i].len};
    rc = ps5wl_core_ctl(LKL_CTL_RAM, &ram);
    LOG("E3 DONATE rc=%d donated=%llu nruns=%u why=%u", rc, (unsigned long long)ram.donated, ram.nruns, ram.why);
    CHECK(rc == 0 && ram.nruns >= 3, "three runs donated");
    if (rc) goto done;
    donated = true;
    /* The donated frames are the core's now: drop this process's own views. */
    for (unsigned i = 0; i < 3; i++) {
        int urc = sceKernelMunmap(run[i].va, run[i].len);
        LOG("E3 drop own view run%u rc=%#x", i, urc);
        if (urc) goto done;
        run[i].mapped = false;
    }

    /* Window: a real direct-memory vm entry whose pages the core replaces. */
    const size_t pitch_guess = GUEST_STRIDE;
    const size_t window_len = (pitch_guess * H + GROUP - 1) & ~(size_t)(GROUP - 1);
    const size_t window_resv = run_len[0] + run_len[1] + run_len[2]; /* experiment B maps all three whole runs */
    /* A RESERVED range (sceKernelReserveVirtualRange, what RADV and the
     * session's RAMMAP windows use): a vm entry with no backing and no PTEs, so
     * strict MAP accepts it and nothing else can land on it. (An anonymous
     * RW mmap is NOT empty on the PS5: it is populated at mmap time, and g39
     * got EEXIST from the core.) */
    void *anon = NULL;
    int rsv = sceKernelReserveVirtualRange(&anon, window_resv, 0, GROUP);
    CHECK(rsv == 0 && anon && !((uintptr_t)anon & (GROUP - 1)), "reserved window rc=%d %p len=%zu", rsv, anon, window_len);
    if (rsv || !anon) goto done;
    window.va = anon; window.len = window_len; window.mapped = false; window.allocated = false;
    anon_window = true;
    /* Ladder: one 16 KiB segment first, then the three-run window; stop at the
     * first refusal. */
    struct lkl_ctl_rammap_args map;
    memset(&map, 0, sizeof(map));
    map.size = sizeof(map);
    map.cmd = LKL_RAMMAP_MAP;
    map.flags = LKL_RAMMAP_F_WRITE | LKL_RAMMAP_F_DONATED | WINDOW_FLAGS;
    map.va = (uint64_t)(uintptr_t)window.va;
    map.count = 1;
    map.seg[0] = (struct lkl_rammap_seg){0, GROUP};
    rc = ps5wl_core_ctl(LKL_CTL_RAMMAP, &map);
    LOG("E3 step1 RAMMAP MAP one 16 KiB segment DONATED|%s rc=%d nmaps=%u", WINDOW_NAME, rc, map.nmaps);
    CHECK(rc == 0, "step 1: one 16 KiB donated segment entered into the untouched window");
    if (rc) goto done;
    mapped_window = true;
    {
        volatile uint32_t *w = window.va;
        for (unsigned i = 0; i < GROUP / 4; i++) w[i] = 0x1badf00du + i;
        unsigned bad1 = 0;
        for (unsigned i = 0; i < GROUP / 4; i++) if (w[i] != 0x1badf00du + i) bad1++;
        CHECK(bad1 == 0, "step 1: CPU write/read through the replaced pages (mismatches=%u)", bad1);
        if (bad1) goto done;
    }
    {
        struct lkl_ctl_rammap_args un;
        memset(&un, 0, sizeof(un));
        un.size = sizeof(un); un.cmd = LKL_RAMMAP_UNMAP; un.va = (uint64_t)(uintptr_t)window.va;
        int urc = ps5wl_core_ctl(LKL_CTL_RAMMAP, &un);
        CHECK(urc == 0, "step 1: RAMMAP UNMAP rc=%d", urc);
        if (urc) goto done;
        mapped_window = false;
    }
    memset(&map, 0, sizeof(map));
    map.size = sizeof(map);
    map.cmd = LKL_RAMMAP_MAP;
    map.flags = LKL_RAMMAP_F_WRITE | LKL_RAMMAP_F_DONATED | WINDOW_FLAGS;
    map.va = (uint64_t)(uintptr_t)window.va;
    map.count = 3;
    map.seg[0] = (struct lkl_rammap_seg){0, run_len[0]};
    map.seg[1] = (struct lkl_rammap_seg){run_len[0], run_len[1]};
    map.seg[2] = (struct lkl_rammap_seg){run_len[0] + run_len[1], window_len - run_len[0] - run_len[1]};
    rc = ps5wl_core_ctl(LKL_CTL_RAMMAP, &map);
    LOG("E3 step2 RAMMAP MAP DONATED|%s three runs rc=%d nmaps=%u mapped=%llu", WINDOW_NAME, rc, map.nmaps, (unsigned long long)map.mapped_bytes);
    CHECK(rc == 0, "step 2: RAMMAP entered the three donated runs back to back");
    if (rc) goto done;
    mapped_window = true;
    {
        /* One marker per run boundary: proves the three runs are all visible, back to back. */
        volatile uint8_t *w = window.va;
        size_t marks[] = {0, run_len[0] - 4, run_len[0], run_len[0] + run_len[1] - 4,
                          run_len[0] + run_len[1], window_len - 4};
        unsigned bad2 = 0;
        for (unsigned i = 0; i < 6; i++) *(volatile uint32_t *)(w + marks[i]) = 0xa5a50000u + i;
        for (unsigned i = 0; i < 6; i++) if (*(volatile uint32_t *)(w + marks[i]) != 0xa5a50000u + i) bad2++;
        CHECK(bad2 == 0, "step 2: CPU markers at every run boundary and the last word read back (bad=%u)", bad2);
        if (bad2) goto done;
    }

    {
        void *vas[3] = {window.va, (uint8_t *)window.va + run_len[0], (uint8_t *)window.va + run_len[0] + run_len[1]};
        probe("A-rammap-window", vas, 3);
    }
    /* A: RAMMAP raw-PTE window. g41: RADV's host-pointer import failed with
     * INVALID_EXTERNAL_HANDLE, i.e. the GPU grant (sceKernelMprotect GPU RW)
     * in radv_ps5_memory_grant_gpu refused it (its stderr never reaches the
     * log). Do the grant here and log the SDK's own rc before RADV repeats it. */
    {
        int grc = sceKernelMprotect(window.va, window_len, PROT_CPU_GPU_RW);
        LOG("E3 A: sceKernelMprotect(window, %zu, CPU+GPU RW) on the RAMMAP window rc=%#x", window_len, grc);
        int a_fail = gpu_test(window.va, window_len);
        LOG("E3 A: RADV host-pointer import of the RAMMAP window %s", a_fail ? "FAILED" : "PASSED");
        if (a_fail) failures++;
    }
    {
        struct lkl_ctl_rammap_args un;
        memset(&un, 0, sizeof(un));
        un.size = sizeof(un); un.cmd = LKL_RAMMAP_UNMAP; un.va = (uint64_t)(uintptr_t)window.va;
        int urc = ps5wl_core_ctl(LKL_CTL_RAMMAP, &un);
        CHECK(urc == 0, "A: RAMMAP UNMAP rc=%d", urc);
        if (urc) goto done;
        mapped_window = false;
    }
    /* B: the same donated direct-memory runs as ordinary SDK direct-memory
     * mappings (the process allocated them; the SDK has their physical
     * offsets), placed back to back inside the reservation. These are real vm
     * objects, the kind RADV and the 3D scanout import already use. */
    {
        size_t off = 0;
        unsigned mapped_runs = 0;
        for (unsigned i = 0; i < 3; i++) {
            void *at = (uint8_t *)window.va + off;
            int mrc = sceKernelMapDirectMemory(&at, run_len[i], PROT_CPU_GPU_RW, MAP_FIXED_SDK, run[i].phys, 2u * MIB);
            LOG("E3 B: SDK MapDirectMemory run%u phys=%#llx len=%zu at=%p rc=%#x", i, (unsigned long long)run[i].phys, run_len[i], at, mrc);
            CHECK(!mrc && at == (uint8_t *)window.va + off, "B: run %u mapped into the reservation", i);
            if (mrc || at != (uint8_t *)window.va + off) break;
            mapped_runs++;
            off += run_len[i];
        }
        if (mapped_runs == 3) {
            void *vas[3] = {window.va, (uint8_t *)window.va + run_len[0], (uint8_t *)window.va + run_len[0] + run_len[1]};
            probe("B-sdk-views", vas, 3);
            volatile uint8_t *w = window.va;
            size_t marks[] = {0, run_len[0] - 4, run_len[0], run_len[0] + run_len[1] - 4,
                              run_len[0] + run_len[1], window_len - 4};
            unsigned bad = 0;
            for (unsigned i = 0; i < 6; i++) *(volatile uint32_t *)(w + marks[i]) = 0xc3c30000u + i;
            for (unsigned i = 0; i < 6; i++) if (*(volatile uint32_t *)(w + marks[i]) != 0xc3c30000u + i) bad++;
            CHECK(bad == 0, "B: CPU markers across the three SDK views (bad=%u)", bad);
            int grc = sceKernelMprotect(window.va, window_len, PROT_CPU_GPU_RW);
            LOG("E3 B: sceKernelMprotect(window, %zu, CPU+GPU RW) on the SDK views rc=%#x", window_len, grc);
            if (!bad && gpu_test(window.va, window_len)) failures++;
        }
        size_t at_off = 0;
        for (unsigned i = 0; i < mapped_runs; i++) {
            int urc = sceKernelMunmap((uint8_t *)window.va + at_off, run_len[i]);
            LOG("E3 B: unmap SDK view run%u rc=%#x", i, urc);
            if (urc) failures++;
            at_off += run_len[i];
        }
    }

done:
    if (mapped_window) {
        struct lkl_ctl_rammap_args un;
        memset(&un, 0, sizeof(un));
        un.size = sizeof(un); un.cmd = LKL_RAMMAP_UNMAP; un.va = (uint64_t)(uintptr_t)window.va;
        int urc = ps5wl_core_ctl(LKL_CTL_RAMMAP, &un);
        LOG("E3 RAMMAP UNMAP rc=%d", urc);
        if (urc) failures++;
    }
    if (anon_window) {
        LOG("E3 reserved window kept until process exit (as in the session)");
    } else {
        chunk_free(&window);
    }
    if (donated) {
        struct lkl_ctl_ram_args back;
        memset(&back, 0, sizeof(back));
        back.size = sizeof(back); back.cmd = LKL_RAM_RETURN;
        int brc = ps5wl_core_ctl(LKL_CTL_RAM, &back);
        LOG("E3 RAM_RETURN rc=%d", brc);
        if (brc) failures++;
    }
    for (unsigned i = 0; i < 3; i++) chunk_free(&run[i]);
    for (unsigned i = 0; i < 2; i++) chunk_free(&gap[i]);
    if (bound) {
        struct lkl_ctl_detach_args d;
        memset(&d, 0, sizeof(d));
        d.size = sizeof(d);
        int drc = ps5wl_core_ctl(LKL_CTL_DETACH, &d);
        LOG("E3 core DETACH rc=%d", drc);
        if (drc) failures++;
    }
    if (attached) {
        int mrc = ml_detach();
        LOG("E3 ml_detach rc=%d", mrc);
        if (mrc) failures++;
    }
    LOG("E3 RESULT %s failures=%d", failures ? "FAIL" : "PASS", failures);
    ps5_safety_identify();
    ps5log_flush_wait(1000);
    ps5_process_exit(failures ? 1 : 0);
    return failures != 0;
}
