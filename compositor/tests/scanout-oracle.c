/* E0: execute RADV's CPU host-image-copy path, not a duplicate tile formula.
 * Private scanout ABI: pinned Mesa src/vulkan/util/vk_internal_exts.h:35-42. */
#define _POSIX_C_SOURCE 200809L
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <stdbool.h>
#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "tiling.h"
#include "vk_internal_exts.h"
#ifdef PS5WL_PS5
#include "ps5.h"
#include "ps5log.h"
#include "ps5wl_gpu_budget.h"
/* The console-proven compositor has RADV as a root DT_NEEDED DSO. Sony's
 * foreground rtld refused dlopen("/data/ps5wl/libvulkan.so.1") in the isolated
 * alias oracle, so load it the same way before main instead of using dlopen. */
extern PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance, const char *);
#define ORACLE_PRINTF(...) ps5log(__VA_ARGS__)
#define ORACLE_ERROR(...) ps5log(__VA_ARGS__)
#else
#define ORACLE_PRINTF(...) printf(__VA_ARGS__)
#define ORACLE_ERROR(...) fprintf(stderr, __VA_ARGS__)
#endif
#define WIDTH 1920u
#define HEIGHT 1080u
#define EXTENT (10u * 1024u * 1024u)
#define CHECK(call) do { VkResult r = (call); if (r != VK_SUCCESS) { \
 ORACLE_ERROR("%s: VkResult=%d", #call, r); goto done; } } while (0)
#define LOAD(name) PFN_vk##name p##name = (PFN_vk##name)get(instance, "vk" #name); \
 if (!p##name) { ORACLE_ERROR("missing vk%s", #name); goto done; }
static uint32_t pattern(unsigned x, unsigned y) {
 return 0xff000000u | ((y & 255u) << 16) | ((x & 255u) << 8) | (x >> 8) | ((y >> 8) << 3);
}
int main(int argc, char **argv) {
#ifdef PS5WL_PS5
 (void)argc;
 (void)argv;
 if (ps5log_init("ps5wl-scanout-alias", 9651)) {
  fprintf(stderr, "E1 logger bind failed errno=%d\n", errno);
  ps5_safety_identify();
  ps5_process_exit(1);
 }
 ps5log("E1 main entered pid=%d logport=9651", getpid());
 struct ps5_app_info app_info = {0};
 int app_info_rc = sceKernelGetAppInfo(getpid(), &app_info);
 int running_app = sceSystemServiceGetAppIdOfRunningBigApp();
 ps5log("E1 foreground check info_rc=%#x app_id=%#x running_app=%#x",
  app_info_rc, app_info.app_id, running_app);
 ps5_safety_identify();
 if (app_info_rc || running_app <= 0 ||
     app_info.app_id != (uint32_t)running_app) {
  ps5log("E1 refuses non-foreground process (VideoOut safety)");
  ps5log_flush_wait(1000);
  ps5_process_exit(1);
 }
 if (ps5log_wait_client(5000)) {
  ps5log("E1 no prearmed collector in 5 s; refusing GPU allocation");
  ps5log_flush_wait(1000);
  ps5_process_exit(1);
 }
 int64_t direct_pool = sceKernelGetDirectMemorySize(), free_start = 0;
 size_t direct_free = 0;
 int free_rc = direct_pool <= 0 ? -EINVAL :
   sceKernelAvailableDirectMemorySize(0, direct_pool, 0x4000, &free_start, &direct_free);
 int budget_rc = free_rc ? EINVAL : ps5wl_gpu_budget_configure(
   UINT64_C(409) << 20, direct_free, UINT64_C(512) << 20);
 if (budget_rc) {
  ORACLE_ERROR("E1 native GPU budget refused pool=%lld free=%zu query=%d budget=%d",
    (long long)direct_pool, direct_free, free_rc, budget_rc);
  ps5log_flush_wait(1000);
  ps5_process_exit(1);
 }
#else
 if (argc != 2) { ORACLE_ERROR("usage: %s RADV_HOST_MODEL_SO\n", argv[0]); return 2; }
 const char *path = argv[1];
#endif
 int result = 1;
#ifdef PS5WL_PS5
 void *host = NULL;
#else
 void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL), *host = NULL;
#endif
 uint32_t *linear = NULL, *imported_pixels = NULL;
#ifdef PS5WL_PS5
 int64_t direct_physical = 0;
 bool direct_allocated = false;
#endif
 VkInstance instance = VK_NULL_HANDLE;
 VkDevice device = VK_NULL_HANDLE, importer = VK_NULL_HANDLE;
 VkImage image = VK_NULL_HANDLE, imported_image = VK_NULL_HANDLE;
 VkDeviceMemory memory = VK_NULL_HANDLE, imported_memory = VK_NULL_HANDLE;
#ifdef PS5WL_PS5
 VkCommandPool command_pool = VK_NULL_HANDLE;
 PFN_vkDestroyCommandPool destroy_command_pool = NULL;
#endif
 PFN_vkDestroyInstance destroy_instance = NULL;
 PFN_vkDestroyDevice destroy_device = NULL;
 PFN_vkDestroyImage destroy_image = NULL;
 PFN_vkFreeMemory free_memory = NULL;
#ifdef PS5WL_PS5
 PFN_vkGetInstanceProcAddr get = vk_icdGetInstanceProcAddr;
 ORACLE_PRINTF("E1 RADV root DT_NEEDED symbol=%p", (void *)get);
#else
 if (!library) { ORACLE_ERROR("dlopen: %s", dlerror()); goto done; }
 PFN_vkGetInstanceProcAddr get = (PFN_vkGetInstanceProcAddr)dlsym(library, "vk_icdGetInstanceProcAddr");
 if (!get) { ORACLE_ERROR("missing ICD resolver"); goto done; }
#endif
 LOAD(CreateInstance);
 VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "ps5wl-E0", .apiVersion = VK_API_VERSION_1_4};
 VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
 CHECK(pCreateInstance(&ici, NULL, &instance));
 destroy_instance = (PFN_vkDestroyInstance)get(instance, "vkDestroyInstance");
 LOAD(EnumeratePhysicalDevices);
 LOAD(GetPhysicalDeviceProperties);
 LOAD(GetPhysicalDeviceProperties2);
 LOAD(GetPhysicalDeviceQueueFamilyProperties);
 LOAD(CreateDevice);
 VkPhysicalDevice physical; uint32_t count = 1;
 CHECK(pEnumeratePhysicalDevices(instance, &count, &physical));
 VkPhysicalDeviceProperties props;
 pGetPhysicalDeviceProperties(physical, &props);
 ORACLE_PRINTF("device=%s", props.deviceName);
 if (!strstr(props.deviceName, "PlayStation 5")) { ORACLE_ERROR("not the PS5 RADV device"); goto done; }
 VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
 VkPhysicalDeviceProperties2 pp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &hp};
 pGetPhysicalDeviceProperties2(physical, &pp);
 uint32_t families = 0; pGetPhysicalDeviceQueueFamilyProperties(physical, &families, NULL);
 VkQueueFamilyProperties *qp = calloc(families, sizeof(*qp));
 if (!qp) goto done;
 pGetPhysicalDeviceQueueFamilyProperties(physical, &families, qp);
 uint32_t family = 0; while (family < families && !(qp[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++family;
 free(qp); if (family == families) goto done;
 float priority = 1;
 VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
 const char *extensions[] = {VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME};
 VkPhysicalDeviceVulkan14Features features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES, .hostImageCopy = VK_TRUE};
 VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &features, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci, .enabledExtensionCount = 1, .ppEnabledExtensionNames = extensions};
 CHECK(pCreateDevice(physical, &dci, NULL, &device));
 destroy_device = (PFN_vkDestroyDevice)get(instance, "vkDestroyDevice");
 destroy_image = (PFN_vkDestroyImage)get(instance, "vkDestroyImage");
 free_memory = (PFN_vkFreeMemory)get(instance, "vkFreeMemory");
 LOAD(CreateImage); LOAD(GetImageMemoryRequirements); LOAD(GetMemoryHostPointerPropertiesEXT);
 LOAD(CopyImageToMemory);
 LOAD(AllocateMemory); LOAD(BindImageMemory); LOAD(TransitionImageLayout); LOAD(CopyMemoryToImage);
#ifdef PS5WL_PS5
 LOAD(CreateCommandPool); LOAD(DestroyCommandPool); LOAD(AllocateCommandBuffers);
 LOAD(BeginCommandBuffer); LOAD(EndCommandBuffer); LOAD(CmdClearColorImage);
 LOAD(GetDeviceQueue); LOAD(QueueSubmit); LOAD(QueueWaitIdle);
 destroy_command_pool = pDestroyCommandPool;
#endif
 VkExternalMemoryImageCreateInfo external = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
 struct wsi_image_create_info scanout = {.sType = VK_STRUCTURE_TYPE_WSI_IMAGE_CREATE_INFO_MESA, .pNext = &external, .scanout = true};
 VkImageCreateInfo image_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &scanout, .flags = VK_IMAGE_CREATE_ALIAS_BIT, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = {WIDTH, HEIGHT, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_HOST_TRANSFER_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
 CHECK(pCreateImage(device, &image_info, NULL, &image));
 VkMemoryRequirements req; pGetImageMemoryRequirements(device, image, &req);
 ORACLE_PRINTF("image_bytes=%" PRIu64 " alignment=%" PRIu64 " host_alignment=%" PRIu64 " extent=%u", req.size, req.alignment, hp.minImportedHostPointerAlignment, EXTENT);
 size_t alignment = req.alignment > hp.minImportedHostPointerAlignment ? req.alignment : hp.minImportedHostPointerAlignment;
 if (!alignment || req.size > EXTENT || EXTENT % alignment || 0x200000u % alignment) { ORACLE_ERROR("10 MiB extent / 2 MiB base cannot satisfy image requirements"); goto done; }
#ifdef PS5WL_PS5
 int direct_rc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), EXTENT,
  0x200000, 12, &direct_physical);
 if (direct_rc) { ORACLE_ERROR("direct allocation rc=%#x", direct_rc); goto done; }
 direct_allocated = true;
 void *direct_mapping = NULL;
 direct_rc = sceKernelMapDirectMemory(&direct_mapping, EXTENT, 0x33, 0, direct_physical, 0x200000);
 if (direct_rc) { ORACLE_ERROR("direct map rc=%#x", direct_rc); goto done; }
 host = direct_mapping;
#else
 if (posix_memalign(&host, alignment, EXTENT)) goto done;
#endif
 memset(host, 0xa5, EXTENT);
 VkMemoryHostPointerPropertiesEXT host_props = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
 CHECK(pGetMemoryHostPointerPropertiesEXT(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host, &host_props));
 uint32_t bits = req.memoryTypeBits & host_props.memoryTypeBits;
 if (!bits) { ORACLE_ERROR("no compatible host memory type"); goto done; }
 VkImportMemoryHostPointerInfoEXT import = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = host};
 VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import, .allocationSize = EXTENT, .memoryTypeIndex = __builtin_ctz(bits)};
 CHECK(pAllocateMemory(device, &ai, NULL, &memory)); CHECK(pBindImageMemory(device, image, memory, 0));
 VkHostImageLayoutTransitionInfo transition = {.sType = VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO, .image = image, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
 /* The renderer uses a separate VkDevice: prove it imports the same PS5
  * optimal-tiled image memory, with identical image parameters and without
  * creating a CPU-uploaded texture. Transition both aliases BEFORE writes:
  * UNDEFINED -> GENERAL after a write would legally discard the pixels. */
 CHECK(pCreateDevice(physical, &dci, NULL, &importer));
 CHECK(pCreateImage(importer, &image_info, NULL, &imported_image));
 VkMemoryRequirements import_req;
 pGetImageMemoryRequirements(importer, imported_image, &import_req);
 VkMemoryHostPointerPropertiesEXT import_props = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
 CHECK(pGetMemoryHostPointerPropertiesEXT(importer, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host, &import_props));
 uint32_t import_bits = import_req.memoryTypeBits & import_props.memoryTypeBits;
 if (!import_bits || import_req.size > EXTENT || import_req.alignment > alignment) {
  ORACLE_ERROR("importer image memory incompatible: bytes=%" PRIu64 " alignment=%" PRIu64 " bits=%#x", import_req.size, import_req.alignment, import_bits);
  goto done;
 }
 VkMemoryAllocateInfo iai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import, .allocationSize = EXTENT, .memoryTypeIndex = __builtin_ctz(import_bits)};
 CHECK(pAllocateMemory(importer, &iai, NULL, &imported_memory));
 CHECK(pBindImageMemory(importer, imported_image, imported_memory, 0));
 transition.image = imported_image;
 CHECK(pTransitionImageLayout(importer, 1, &transition));
 transition.image = image;
 CHECK(pTransitionImageLayout(device, 1, &transition));
 linear = malloc(WIDTH * HEIGHT * 4); if (!linear) goto done;
 for (unsigned y = 0; y < HEIGHT; ++y) for (unsigned x = 0; x < WIDTH; ++x) linear[y * WIDTH + x] = pattern(x, y);
 VkMemoryToImageCopy region = {.sType = VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY, .pHostPointer = linear, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {WIDTH, HEIGHT, 1}};
 VkCopyMemoryToImageInfo copy = {.sType = VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO, .dstImage = image, .dstImageLayout = VK_IMAGE_LAYOUT_GENERAL, .regionCount = 1, .pRegions = &region};
 CHECK(pCopyMemoryToImage(device, &copy));
 imported_pixels = calloc(WIDTH * HEIGHT, sizeof(*imported_pixels));
 if (!imported_pixels) goto done;
 VkImageToMemoryCopy read_region = {.sType = VK_STRUCTURE_TYPE_IMAGE_TO_MEMORY_COPY, .pHostPointer = imported_pixels, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {WIDTH, HEIGHT, 1}};
 VkCopyImageToMemoryInfo readback = {.sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_MEMORY_INFO, .srcImage = imported_image, .srcImageLayout = VK_IMAGE_LAYOUT_GENERAL, .regionCount = 1, .pRegions = &read_region};
 CHECK(pCopyImageToMemory(importer, &readback));
 size_t alias_mismatches = 0;
 for (unsigned y = 0; y < HEIGHT; ++y) for (unsigned x = 0; x < WIDTH; ++x)
  if (imported_pixels[y * WIDTH + x] != linear[y * WIDTH + x]) {
   if (alias_mismatches < 8) ORACLE_ERROR("alias pixel mismatch x=%u y=%u expected=%08x got=%08x", x, y, linear[y * WIDTH + x], imported_pixels[y * WIDTH + x]);
   ++alias_mismatches;
  }
 ORACLE_PRINTF("E1 cross-device import pixels=%u mismatches=%zu result=%s", WIDTH * HEIGHT, alias_mismatches, alias_mismatches ? "FAIL" : "PASS");
 if (alias_mismatches) goto done;
 size_t mismatches = 0, maximum = 0;
 for (unsigned y = 0; y < HEIGHT; ++y) for (unsigned x = 0; x < WIDTH; ++x) {
  size_t offset = (y / 128) * (128 * WIDTH) + (x / 512) * 65536 + tile_offset(x % 512, y % 128);
  if ((offset + 1) * 4 > maximum) maximum = (offset + 1) * 4;
  if (offset >= EXTENT / 4 || ((uint32_t *)host)[offset] != linear[y * WIDTH + x]) {
   if (mismatches < 8) ORACLE_ERROR("mismatch x=%u y=%u byte=%zu expected=%08x actual=%08x", x, y, offset * 4, linear[y * WIDTH + x], offset < EXTENT / 4 ? ((uint32_t *)host)[offset] : 0);
   ++mismatches;
  }
 }
 ORACLE_PRINTF("E0 pixels=%u mismatches=%zu maximum_byte_end=%zu tile_extent=%u RESULT %s", WIDTH * HEIGHT, mismatches, maximum, PS5_TILE_EXTENT(WIDTH, HEIGHT), mismatches ? "FAIL" : "PASS");
 if (mismatches) goto done;
#ifdef PS5WL_PS5
 /* GPU-produced pixels, independently read via the importer's alias.
  * Neither the host nor the compositor copies this VkImage after submit. */
 VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
  .queueFamilyIndex = family};
 CHECK(pCreateCommandPool(device, &pool_info, NULL, &command_pool));
 VkCommandBufferAllocateInfo cb_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
  .commandPool = command_pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
 VkCommandBuffer cb = VK_NULL_HANDLE;
 CHECK(pAllocateCommandBuffers(device, &cb_info, &cb));
 VkCommandBufferBeginInfo begin_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
  .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
 CHECK(pBeginCommandBuffer(cb, &begin_info));
 VkClearColorValue green = {.float32 = {0.0f, 1.0f, 0.0f, 1.0f}};
 VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
 pCmdClearColorImage(cb, image, VK_IMAGE_LAYOUT_GENERAL, &green, 1, &range);
 CHECK(pEndCommandBuffer(cb));
 VkQueue queue = VK_NULL_HANDLE; pGetDeviceQueue(device, family, 0, &queue);
 VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
  .commandBufferCount = 1, .pCommandBuffers = &cb};
 CHECK(pQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
 CHECK(pQueueWaitIdle(queue));
 memset(imported_pixels, 0xcc, WIDTH * HEIGHT * 4);
 CHECK(pCopyImageToMemory(importer, &readback));
 size_t gpu_mismatches = 0;
 for (unsigned i = 0; i < WIDTH * HEIGHT; i++)
  if (imported_pixels[i] != 0xff00ff00u) {
   if (gpu_mismatches < 8)
    ORACLE_ERROR("GPU alias mismatch pixel=%u expected=%08x actual=%08x",
      i, 0xff00ff00u, imported_pixels[i]);
   ++gpu_mismatches;
  }
 ORACLE_PRINTF("E1 GPU-produced alias pixels=%u mismatches=%zu result=%s",
  WIDTH * HEIGHT, gpu_mismatches, gpu_mismatches ? "FAIL" : "PASS");
 result = gpu_mismatches != 0;
#else
 result = 0;
#endif
 done:
#ifdef PS5WL_PS5
 if (command_pool && destroy_command_pool) destroy_command_pool(device, command_pool, NULL);
#endif
 if (image && destroy_image) destroy_image(device, image, NULL);
 if (memory && free_memory) free_memory(device, memory, NULL);
 if (imported_image && destroy_image) destroy_image(importer, imported_image, NULL);
 if (imported_memory && free_memory) free_memory(importer, imported_memory, NULL);
 if (importer && destroy_device) destroy_device(importer, NULL);
 if (device && destroy_device) destroy_device(device, NULL);
 if (instance && destroy_instance) destroy_instance(instance, NULL);
 free(imported_pixels); free(linear);
#ifdef PS5WL_PS5
 bool mapped_retained = false;
 if (host) {
  int unmap_rc = sceKernelMunmap(host, EXTENT);
  ORACLE_PRINTF("E1 direct unmap rc=%#x", unmap_rc);
  if (unmap_rc) { result = 1; mapped_retained = true; }
 }
 if (direct_allocated && !mapped_retained) {
  int release_rc = sceKernelReleaseDirectMemory(direct_physical, EXTENT);
  ORACLE_PRINTF("E1 direct release rc=%#x", release_rc);
  if (release_rc) result = 1;
 }
 if (mapped_retained)
  ORACLE_ERROR("E1 retained direct physical pages because Munmap failed");
#else
 free(host);
#endif
#ifndef PS5WL_PS5
 if (library) dlclose(library);
#else
 ORACLE_PRINTF("E1 RESULT %s", result ? "FAIL" : "PASS");
 ps5log_flush_wait(1000);
 ps5_process_exit(result);
#endif
 return result;
}
