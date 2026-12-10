/* PS5-only, explicitly authorized diagnostic: call from the bound foreground
 * donor's dedicated proof ELF, never from gpud startup or production BO paths.
 * The caller has already attached the core and booted its controlled fixture.
 * This function does not authorize a console run or change the capability gate. */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "lkl_core_abi.h"
#include "../core/ps5_balloon_heap.h"
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

extern PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance, const char *);
extern int32_t sceKernelReserveVirtualRange(void **, size_t, int, size_t);
extern int32_t sceKernelMapDirectMemory(void **, size_t, int, int, int64_t, size_t);
extern int32_t sceKernelMunmap(void *, size_t);
#define PROT_CPU_GPU_RW 0x33
#define MAP_FIXED_SDK 0x10
#define GROUP 16384u
#define DEADLINE_NS UINT64_C(10000000000)
#define READ_PATTERN(i) (UINT32_C(0x13579bdf) ^ (uint32_t)(i) * UINT32_C(0x9e3779b9))
#define WRITE_PATTERN UINT32_C(0x6b1d4a27)

/* Each function is loaded from the same RADV instance/device under test. */
#define VK_FNS(X) X(CreateInstance) X(DestroyInstance) X(EnumeratePhysicalDevices) \
    X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceMemoryProperties) \
    X(CreateDevice) X(DestroyDevice) X(GetDeviceQueue) X(GetDeviceProcAddr) \
    X(GetMemoryHostPointerPropertiesEXT) X(CreateBuffer) X(DestroyBuffer) \
    X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindBufferMemory) \
    X(MapMemory) X(UnmapMemory) X(CreateCommandPool) X(DestroyCommandPool) \
    X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) \
    X(CmdCopyBuffer) X(CmdFillBuffer) X(CmdPipelineBarrier) X(QueueSubmit) \
    X(CreateFence) X(DestroyFence) X(WaitForFences)
#define DECL(name) PFN_vk##name name;
struct proof_vk { VK_FNS(DECL) };
#undef DECL

static int proof_gpu(uint32_t *loan, bool *submitted_and_unretired)
{
    struct proof_vk f = {0};
    PFN_vkGetInstanceProcAddr get = vk_icdGetInstanceProcAddr;
    f.CreateInstance = (PFN_vkCreateInstance)get(VK_NULL_HANDLE, "vkCreateInstance");
    if (!f.CreateInstance) return ENOSYS;
    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkBuffer borrowed = VK_NULL_HANDLE, readback = VK_NULL_HANDLE;
    VkDeviceMemory borrowed_memory = VK_NULL_HANDLE, readback_memory = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    void *readback_map = NULL;
    int status = EIO;
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1,
        .pApplicationName = "ps5wl-balloon-gpu-proof"};
    const VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
#define TRY(call) do { if ((call) != VK_SUCCESS) goto done; } while (0)
    TRY(f.CreateInstance(&ici, NULL, &instance));
#define LOAD(name) f.name = (PFN_vk##name)get(instance, "vk" #name);
    VK_FNS(LOAD)
#undef LOAD
    if (!f.DestroyInstance || !f.EnumeratePhysicalDevices || !f.GetPhysicalDeviceQueueFamilyProperties ||
        !f.GetPhysicalDeviceMemoryProperties || !f.CreateDevice || !f.GetDeviceProcAddr)
        goto done;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    uint32_t count = 1;
    TRY(f.EnumeratePhysicalDevices(instance, &count, &physical));
    if (!count) goto done;
    uint32_t families = 0, family = UINT32_MAX;
    f.GetPhysicalDeviceQueueFamilyProperties(physical, &families, NULL);
    VkQueueFamilyProperties *queue_props = calloc(families, sizeof(*queue_props));
    if (!queue_props) goto done;
    f.GetPhysicalDeviceQueueFamilyProperties(physical, &families, queue_props);
    for (uint32_t i = 0; i < families; ++i)
        if (queue_props[i].queueCount && (queue_props[i].queueFlags & VK_QUEUE_TRANSFER_BIT)) {
            family = i;
            break;
        }
    free(queue_props);
    if (family == UINT32_MAX) goto done;
    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const char *ext = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
        .enabledExtensionCount = 1, .ppEnabledExtensionNames = &ext};
    TRY(f.CreateDevice(physical, &dci, NULL, &device));
#define LOAD_DEVICE(name) if (!f.name) f.name = (PFN_vk##name)f.GetDeviceProcAddr(device, "vk" #name);
    VK_FNS(LOAD_DEVICE)
#undef LOAD_DEVICE
#define REQUIRE(name) if (!f.name) goto done;
    VK_FNS(REQUIRE)
#undef REQUIRE
    VkPhysicalDeviceMemoryProperties properties;
    f.GetPhysicalDeviceMemoryProperties(physical, &properties);
    VkMemoryHostPointerPropertiesEXT host = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    TRY(f.GetMemoryHostPointerPropertiesEXT(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                            loan, &host));
    VkExternalMemoryBufferCreateInfo external = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &external,
        .size = GROUP, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    TRY(f.CreateBuffer(device, &bci, NULL, &borrowed));
    VkMemoryRequirements req;
    f.GetBufferMemoryRequirements(device, borrowed, &req);
    if (req.size > GROUP) goto done;
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < properties.memoryTypeCount; i++)
        if ((host.memoryTypeBits & req.memoryTypeBits & (1u << i)) &&
            (properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            type = i;
            break;
        }
    if (type == UINT32_MAX) goto done;
    VkImportMemoryHostPointerInfoEXT import = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = loan};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import,
        .allocationSize = GROUP, .memoryTypeIndex = type};
    TRY(f.AllocateMemory(device, &ai, NULL, &borrowed_memory));
    TRY(f.BindBufferMemory(device, borrowed, borrowed_memory, 0));
    bci.pNext = NULL;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    TRY(f.CreateBuffer(device, &bci, NULL, &readback));
    f.GetBufferMemoryRequirements(device, readback, &req);
    type = UINT32_MAX;
    for (uint32_t i = 0; i < properties.memoryTypeCount; i++)
        if ((req.memoryTypeBits & (1u << i)) &&
            (properties.memoryTypes[i].propertyFlags &
             (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            type = i;
            break;
        }
    if (type == UINT32_MAX) goto done;
    ai.pNext = NULL; ai.allocationSize = req.size; ai.memoryTypeIndex = type;
    TRY(f.AllocateMemory(device, &ai, NULL, &readback_memory));
    TRY(f.BindBufferMemory(device, readback, readback_memory, 0));
    TRY(f.MapMemory(device, readback_memory, 0, GROUP, 0, &readback_map));
    for (uint32_t i = 0; i < GROUP / 4; i++) loan[i] = READ_PATTERN(i);
    for (uint32_t i = 0; i < GROUP / 64; i++)
        __asm__ volatile("clflushopt %0" : "+m"(*(volatile char *)((char *)loan + i * 64)));
    __asm__ volatile("mfence" ::: "memory");
    VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = family};
    TRY(f.CreateCommandPool(device, &pci, NULL, &pool));
    VkCommandBuffer cb;
    VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    TRY(f.AllocateCommandBuffers(device, &cai, &cb));
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    TRY(f.BeginCommandBuffer(cb, &begin));
    VkBufferMemoryBarrier host_to_gpu = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = borrowed, .size = GROUP};
    f.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 1, &host_to_gpu, 0, NULL);
    VkBufferCopy region = {.size = GROUP};
    f.CmdCopyBuffer(cb, borrowed, readback, 1, &region);
    VkBufferMemoryBarrier copy_to_fill = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = borrowed, .size = GROUP};
    f.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 1, &copy_to_fill, 0, NULL);
    f.CmdFillBuffer(cb, borrowed, 0, GROUP, WRITE_PATTERN);
    VkBufferMemoryBarrier gpu_to_host[2] = {
        {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .buffer = readback, .size = GROUP},
        {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .buffer = borrowed, .size = GROUP},
    };
    f.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 0, NULL, 2, gpu_to_host, 0, NULL);
    TRY(f.EndCommandBuffer(cb));
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    TRY(f.CreateFence(device, &fci, NULL, &fence));
    VkQueue queue;
    f.GetDeviceQueue(device, family, 0, &queue);
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    *submitted_and_unretired = true;
    TRY(f.QueueSubmit(queue, 1, &submit, fence));
    if (f.WaitForFences(device, 1, &fence, VK_TRUE, DEADLINE_NS) != VK_SUCCESS) goto done;
    *submitted_and_unretired = false;
    for (uint32_t i = 0; i < GROUP / 4; i++)
        if (((uint32_t *)readback_map)[i] != READ_PATTERN(i)) goto done;
    for (uint32_t i = 0; i < GROUP / 64; i++)
        __asm__ volatile("clflushopt %0" : "+m"(*(volatile char *)((char *)loan + i * 64)));
    __asm__ volatile("mfence" ::: "memory");
    for (uint32_t i = 0; i < GROUP / 4; i++) if (loan[i] != WRITE_PATTERN) goto done;
    status = 0;
 done:
    /* No teardown, unmap or PUT on uncertain GPU completion. The operator's
     * bounded process gate must preserve this allocation until GPU retirement. */
    if (*submitted_and_unretired) return EBUSY;
    if (readback_map) f.UnmapMemory(device, readback_memory);
    if (fence) f.DestroyFence(device, fence, NULL);
    if (pool) f.DestroyCommandPool(device, pool, NULL);
    if (readback) f.DestroyBuffer(device, readback, NULL);
    if (borrowed) f.DestroyBuffer(device, borrowed, NULL);
    if (readback_memory) f.FreeMemory(device, readback_memory, NULL);
    if (borrowed_memory) f.FreeMemory(device, borrowed_memory, NULL);
    if (device) f.DestroyDevice(device, NULL);
    if (instance && f.DestroyInstance) f.DestroyInstance(instance, NULL);
    return status;
#undef TRY
}

/* The diagnostic caller passes an interior 16 KiB guest group, not an edge
 * group. GET resolves its direct offset inside a retained donor allocation;
 * never infer an SDK offset from a PA. */
int ps5wl_balloon_gpu_proof(int (*ctl)(unsigned, void *), uint64_t interior_off)
{
    struct lkl_ctl_balloon_args a = {.size = sizeof(a), .cmd = LKL_BALLOON_GET,
                                      .guest_off = interior_off};
    if (!ctl || interior_off % GROUP || ctl(LKL_CTL_BALLOON, &a)) return ENXIO;
    const uint64_t guest_off = a.guest_off, epoch = a.epoch;
    if (!epoch || (guest_off | a.sdk_offset | a.pa) % GROUP) return EINVAL; /* keep pin on bad metadata */
    void *reserved = NULL;
    if (sceKernelReserveVirtualRange(&reserved, GROUP, 0, GROUP) != 0 || !reserved) return ENOMEM;
    void *mapped = reserved;
    int rc = sceKernelMapDirectMemory(&mapped, GROUP, PROT_CPU_GPU_RW, MAP_FIXED_SDK, (int64_t)a.sdk_offset, GROUP);
    if (rc || mapped != reserved) return EIO; /* preserve the pin and any view on refusal */
    struct lkl_ctl_ram_args probe = {.size = sizeof(probe), .cmd = LKL_RAM_PROBE, .count = 1};
    probe.ext[0].va = (uintptr_t)mapped;
    if (ctl(LKL_CTL_RAM, &probe) || !probe.lvl[0] || probe.ext[0].len != a.pa) return EIO;
    bool busy = false;
    rc = proof_gpu(mapped, &busy);
    if (busy) return EBUSY;
    if (sceKernelMunmap(mapped, GROUP) != 0) return EIO;
    a = (struct lkl_ctl_balloon_args){.size = sizeof(a), .cmd = LKL_BALLOON_PUT,
                                       .guest_off = guest_off, .epoch = epoch};
    if (ctl(LKL_CTL_BALLOON, &a)) return EBUSY;
    return rc;
}
