/* E0: execute RADV's CPU host-image-copy path, not a duplicate tile formula.
 * Private scanout ABI: pinned Mesa src/vulkan/util/vk_internal_exts.h:35-42. */
#define _POSIX_C_SOURCE 200809L
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <stdbool.h>
#include <dlfcn.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tiling.h"
#include "vk_internal_exts.h"
#define WIDTH 1920u
#define HEIGHT 1080u
#define EXTENT (10u * 1024u * 1024u)
#define CHECK(call) do { VkResult r = (call); if (r != VK_SUCCESS) { \
 fprintf(stderr, "%s: VkResult=%d\n", #call, r); goto done; } } while (0)
#define LOAD(name) PFN_vk##name p##name = (PFN_vk##name)get(instance, "vk" #name); \
 if (!p##name) { fprintf(stderr, "missing vk%s\n", #name); goto done; }
static uint32_t pattern(unsigned x, unsigned y) {
 return 0xff000000u | ((y & 255u) << 16) | ((x & 255u) << 8) | (x >> 8) | ((y >> 8) << 3);
}
int main(int argc, char **argv) {
 if (argc != 2) { fprintf(stderr, "usage: %s RADV_HOST_MODEL_SO\n", argv[0]); return 2; }
 int result = 1;
 void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL), *host = NULL;
 uint32_t *linear = NULL;
 VkInstance instance = VK_NULL_HANDLE;
 VkDevice device = VK_NULL_HANDLE;
 VkImage image = VK_NULL_HANDLE;
 VkDeviceMemory memory = VK_NULL_HANDLE;
 PFN_vkDestroyInstance destroy_instance = NULL;
 PFN_vkDestroyDevice destroy_device = NULL;
 PFN_vkDestroyImage destroy_image = NULL;
 PFN_vkFreeMemory free_memory = NULL;
 if (!library) { fprintf(stderr, "dlopen: %s\n", dlerror()); goto done; }
 PFN_vkGetInstanceProcAddr get = (PFN_vkGetInstanceProcAddr)dlsym(library, "vk_icdGetInstanceProcAddr");
 if (!get) { fprintf(stderr, "missing ICD resolver\n"); goto done; }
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
 printf("device=%s\n", props.deviceName);
 if (!strstr(props.deviceName, "PlayStation 5")) { fprintf(stderr, "not the PS5 host model\n"); goto done; }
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
 LOAD(AllocateMemory); LOAD(BindImageMemory); LOAD(TransitionImageLayout); LOAD(CopyMemoryToImage);
 VkExternalMemoryImageCreateInfo external = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
 struct wsi_image_create_info scanout = {.sType = VK_STRUCTURE_TYPE_WSI_IMAGE_CREATE_INFO_MESA, .pNext = &external, .scanout = true};
 VkImageCreateInfo image_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &scanout, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = {WIDTH, HEIGHT, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_HOST_TRANSFER_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
 CHECK(pCreateImage(device, &image_info, NULL, &image));
 VkMemoryRequirements req; pGetImageMemoryRequirements(device, image, &req);
 printf("image_bytes=%" PRIu64 " alignment=%" PRIu64 " host_alignment=%" PRIu64 " extent=%u\n", req.size, req.alignment, hp.minImportedHostPointerAlignment, EXTENT);
 size_t alignment = req.alignment > hp.minImportedHostPointerAlignment ? req.alignment : hp.minImportedHostPointerAlignment;
 if (!alignment || req.size > EXTENT || EXTENT % alignment || 0x200000u % alignment) { fprintf(stderr, "10 MiB extents / 2 MiB base cannot satisfy image requirements\n"); goto done; }
 if (posix_memalign(&host, alignment, EXTENT)) goto done;
 memset(host, 0xa5, EXTENT);
 VkMemoryHostPointerPropertiesEXT host_props = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
 CHECK(pGetMemoryHostPointerPropertiesEXT(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host, &host_props));
 uint32_t bits = req.memoryTypeBits & host_props.memoryTypeBits;
 if (!bits) { fprintf(stderr, "no compatible host memory type\n"); goto done; }
 VkImportMemoryHostPointerInfoEXT import = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = host};
 VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import, .allocationSize = EXTENT, .memoryTypeIndex = __builtin_ctz(bits)};
 CHECK(pAllocateMemory(device, &ai, NULL, &memory)); CHECK(pBindImageMemory(device, image, memory, 0));
 VkHostImageLayoutTransitionInfo transition = {.sType = VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO, .image = image, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
 CHECK(pTransitionImageLayout(device, 1, &transition));
 linear = malloc(WIDTH * HEIGHT * 4); if (!linear) goto done;
 for (unsigned y = 0; y < HEIGHT; ++y) for (unsigned x = 0; x < WIDTH; ++x) linear[y * WIDTH + x] = pattern(x, y);
 VkMemoryToImageCopy region = {.sType = VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY, .pHostPointer = linear, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {WIDTH, HEIGHT, 1}};
 VkCopyMemoryToImageInfo copy = {.sType = VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO, .dstImage = image, .dstImageLayout = VK_IMAGE_LAYOUT_GENERAL, .regionCount = 1, .pRegions = &region};
 CHECK(pCopyMemoryToImage(device, &copy));
 size_t mismatches = 0, maximum = 0;
 for (unsigned y = 0; y < HEIGHT; ++y) for (unsigned x = 0; x < WIDTH; ++x) {
  size_t offset = (y / 128) * (128 * WIDTH) + (x / 512) * 65536 + tile_offset(x % 512, y % 128);
  if ((offset + 1) * 4 > maximum) maximum = (offset + 1) * 4;
  if (offset >= EXTENT / 4 || ((uint32_t *)host)[offset] != linear[y * WIDTH + x]) {
   if (mismatches < 8) fprintf(stderr, "mismatch x=%u y=%u byte=%zu expected=%08x actual=%08x\n", x, y, offset * 4, linear[y * WIDTH + x], offset < EXTENT / 4 ? ((uint32_t *)host)[offset] : 0);
   ++mismatches;
  }
 }
 printf("E0 pixels=%u mismatches=%zu maximum_byte_end=%zu tile_extent=%u RESULT %s\n", WIDTH * HEIGHT, mismatches, maximum, PS5_TILE_EXTENT(WIDTH, HEIGHT), mismatches ? "FAIL" : "PASS");
 result = mismatches != 0;
 done:
 if (image && destroy_image) destroy_image(device, image, NULL);
 if (memory && free_memory) free_memory(device, memory, NULL);
 if (device && destroy_device) destroy_device(device, NULL);
 if (instance && destroy_instance) destroy_instance(instance, NULL);
 free(linear); free(host); if (library) dlclose(library);
 return result;
}
