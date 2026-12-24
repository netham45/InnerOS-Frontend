/* Host-model test of patch 0199 (and the host-pointer half of 0041): memory RADV imports from a host pointer is given back to its owner
 * (ps5wl_host_pointer_retired) only once the GPU has passed the last submission made before it was freed, once, and never while the
 * queue is lost; ps5wl_host_pointer_imported comes inside vkAllocateMemory. The import counts in VK_EXT_memory_budget's usage, and an
 * image the compositor imports as host memory finds a HOST_COHERENT type among the image's and the pointer's types (wlroots 0005/0010).
 *
 * This program is the GPU server: it defines both hooks (exported with -rdynamic). The host model's marker completes a submission at
 * once; a thread holds it at the previous value while a submission is in flight (as radv-defer-free.c does).
 *   radv-import-retire LIBVULKAN_RADEON */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#define MARKER ((volatile uint32_t *)((2ull << 32) + (16u << 20)))
static int failures;
#define CHECK(c)                                                                                                                           \
   do {                                                                                                                                    \
      if (!(c)) {                                                                                                                          \
         failures++;                                                                                                                       \
         printf("FAIL line %d: %s\n", __LINE__, #c);                                                                                     \
      }                                                                                                                                    \
   } while (0)
#define VK(call)                                                                                                                           \
   do {                                                                                                                                    \
      VkResult r_ = (call);                                                                                                                \
      if (r_ != VK_SUCCESS) {                                                                                                              \
         printf("FAIL line %d: %s = %d\n", __LINE__, #call, r_);                                                                         \
         return 1;                                                                                                                         \
      }                                                                                                                                    \
   } while (0)

/* ---- the GPU server's hooks ---- */
static int imported_calls, retired_calls;
static const void *imported_pointer, *retired_pointer;
static uint64_t imported_bytes, retired_bytes;
__attribute__((visibility("default"))) void
ps5wl_host_pointer_imported(const void *pointer, uint64_t bytes)
{
   imported_calls++;
   imported_pointer = pointer;
   imported_bytes = bytes;
}
__attribute__((visibility("default"))) void
ps5wl_host_pointer_retired(const void *pointer, uint64_t bytes)
{
   retired_calls++;
   retired_pointer = pointer;
   retired_bytes = bytes;
}

static volatile int spinning;
static volatile uint32_t hold;
static uint32_t seq;
static void *
spin(void *unused)
{
   (void)unused;
   while (spinning)
      *MARKER = hold;
   return NULL;
}
/* A submission the GPU has not finished when this returns: the marker stays at the one before. */
static VkResult
held_submit(PFN_vkQueueSubmit submit, VkQueue queue, const VkSubmitInfo *info)
{
   hold = seq;
   spinning = 1;
   pthread_t thread;
   if (pthread_create(&thread, NULL, spin, NULL))
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   VkResult result = submit(queue, 1, info, VK_NULL_HANDLE);
   usleep(200000);
   spinning = 0;
   pthread_join(thread, NULL);
   *MARKER = hold;
   seq++;
   return result;
}

int
main(int argc, char **argv)
{
   if (argc != 2)
      return 2;
   void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!lib) {
      printf("FAIL: %s\n", dlerror());
      return 1;
   }
   PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
   void (*reap_retired)(void) = (void (*)(void))dlsym(lib, "ps5wl_radv_reap_retired");
   VkResult (*negotiate)(uint32_t *) = (VkResult(*)(uint32_t *))dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
   if (!gipa || !reap_retired || !negotiate) {
      printf("FAIL: the driver does not export vk_icdGetInstanceProcAddr, vk_icdNegotiateLoaderICDInterfaceVersion and ps5wl_radv_reap_retired\n");
      return 1;
   }
   uint32_t version = 5;
   VK(negotiate(&version));
   PFN_vkCreateInstance create_instance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
   VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
   VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   VkInstance instance;
   VK(create_instance(&ici, NULL, &instance));
#define INST(n) PFN_##n n = (PFN_##n)gipa(instance, #n)
   INST(vkEnumeratePhysicalDevices);
   INST(vkGetPhysicalDeviceMemoryProperties);
   INST(vkGetPhysicalDeviceMemoryProperties2);
   INST(vkCreateDevice);
   INST(vkGetDeviceProcAddr);
   uint32_t count = 1;
   VkPhysicalDevice pd;
   VkResult r = vkEnumeratePhysicalDevices(instance, &count, &pd);
   if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !count) {
      printf("FAIL: no physical device\n");
      return 1;
   }
   VkPhysicalDeviceMemoryProperties props;
   vkGetPhysicalDeviceMemoryProperties(pd, &props);

   /* The layout: one heap, every type device-local, host-visible and host-coherent. */
   CHECK(props.memoryHeapCount == 1 && (props.memoryHeaps[0].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT));
   const VkMemoryPropertyFlags every = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   for (uint32_t i = 0; i < props.memoryTypeCount; i++)
      CHECK((props.memoryTypes[i].propertyFlags & every) == every);
   printf("layout: %u heap(s), %u types\n", props.memoryHeapCount, props.memoryTypeCount);

   const char *const extensions[] = {VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
                                     VK_EXT_MEMORY_BUDGET_EXTENSION_NAME};
   float priority = 1;
   VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority};
   VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
                             .enabledExtensionCount = 3, .ppEnabledExtensionNames = extensions};
   VkDevice device;
   VK(vkCreateDevice(pd, &dci, NULL, &device));
#define DEV(n) PFN_##n n = (PFN_##n)vkGetDeviceProcAddr(device, #n)
   DEV(vkGetDeviceQueue); DEV(vkCreateCommandPool); DEV(vkAllocateCommandBuffers); DEV(vkBeginCommandBuffer);
   DEV(vkEndCommandBuffer); DEV(vkResetCommandBuffer); DEV(vkQueueSubmit); DEV(vkQueueWaitIdle); DEV(vkAllocateMemory);
   DEV(vkFreeMemory); DEV(vkCreateBuffer); DEV(vkDestroyBuffer); DEV(vkCmdFillBuffer); DEV(vkGetBufferMemoryRequirements);
   DEV(vkBindBufferMemory); DEV(vkCreateImage); DEV(vkDestroyImage); DEV(vkGetImageMemoryRequirements); DEV(vkBindImageMemory);
   DEV(vkGetMemoryHostPointerPropertiesEXT);
   VkQueue queue;
   vkGetDeviceQueue(device, 0, 0, &queue);
   CHECK(*MARKER == 0);

   /* The import: a buffer of 1 MiB of the "server's" memory. */
   const uint64_t bytes = 1u << 20;
   uint8_t *const host = aligned_alloc(1u << 16, bytes);
   memset(host, 0, bytes);
   VkMemoryHostPointerPropertiesEXT host_props = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
   VK(vkGetMemoryHostPointerPropertiesEXT(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host, &host_props));

   /* The compositor's import of a screen window (wlroots 0005/0010): a HOST_COHERENT type among the image's and the pointer's. */
   VkImageCreateInfo image_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                   .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = {256, 256, 1}, .mipLevels = 1, .arrayLayers = 1,
                                   .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                   .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
   VkImage image;
   VK(vkCreateImage(device, &image_info, NULL, &image));
   VkMemoryRequirements image_req;
   vkGetImageMemoryRequirements(device, image, &image_req);
   int window_type = -1;
   for (uint32_t i = 0; i < props.memoryTypeCount && window_type < 0; i++)
      if ((image_req.memoryTypeBits & host_props.memoryTypeBits & (1u << i)) &&
          (props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
         window_type = (int)i;
   printf("host pointer types %#x, image types %#x: window type %d\n", host_props.memoryTypeBits, image_req.memoryTypeBits, window_type);
   CHECK(window_type >= 0);
   vkDestroyImage(device, image, NULL);
   if (window_type < 0) {
      printf("radv-import-retire: FAILED\n");
      fflush(stdout);
      _exit(1);
   }

   VkPhysicalDeviceMemoryBudgetPropertiesEXT budget = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
   VkPhysicalDeviceMemoryProperties2 props2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, .pNext = &budget};
   vkGetPhysicalDeviceMemoryProperties2(pd, &props2);
   const VkDeviceSize usage_before = budget.heapUsage[0];

   VkImportMemoryHostPointerInfoEXT import = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                              .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = host};
   VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import, .allocationSize = bytes,
                              .memoryTypeIndex = (uint32_t)window_type};
   VkDeviceMemory memory;
   VK(vkAllocateMemory(device, &ai, NULL, &memory));
   CHECK(imported_calls == 1 && imported_pointer == host && imported_bytes == bytes && retired_calls == 0);
   vkGetPhysicalDeviceMemoryProperties2(pd, &props2);
   printf("budget usage: %llu before the import, %llu with it\n", (unsigned long long)usage_before,
          (unsigned long long)budget.heapUsage[0]);
   CHECK(budget.heapUsage[0] == usage_before + bytes);

   VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
   VkExternalMemoryBufferCreateInfo external = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                                .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
   bci.pNext = &external;
   VkBuffer buffer;
   VK(vkCreateBuffer(device, &bci, NULL, &buffer));
   VK(vkBindBufferMemory(device, buffer, memory, 0));

   VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
   VkCommandPool pool;
   VK(vkCreateCommandPool(device, &pci, NULL, &pool));
   VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   VkCommandBuffer cb;
   VK(vkAllocateCommandBuffers(device, &cai, &cb));
   VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   VK(vkBeginCommandBuffer(cb, &bi));
   vkCmdFillBuffer(cb, buffer, 0, bytes, 0x12345678);
   VK(vkEndCommandBuffer(cb));
   VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};

   /* 1. Freed while the GPU still runs the fill: not retired until the marker passes it. */
   VK(held_submit(vkQueueSubmit, queue, &si));
   CHECK(*MARKER == seq - 1);
   vkDestroyBuffer(device, buffer, NULL);
   vkFreeMemory(device, memory, NULL);
   CHECK(retired_calls == 0);
   vkGetPhysicalDeviceMemoryProperties2(pd, &props2);
   CHECK(budget.heapUsage[0] == usage_before);
   reap_retired();
   CHECK(retired_calls == 0);
   *MARKER = seq;
   reap_retired();
   CHECK(retired_calls == 1 && retired_pointer == host && retired_bytes == bytes);
   reap_retired();
   VK(vkQueueWaitIdle(queue));
   CHECK(retired_calls == 1);
   printf("retired after the marker: %d call(s)\n", retired_calls);

   /* 2. A lost queue never retires: the GPU may still reach the pages. */
   VK(vkAllocateMemory(device, &ai, NULL, &memory));
   CHECK(imported_calls == 2);
   VK(vkCreateBuffer(device, &bci, NULL, &buffer));
   VK(vkBindBufferMemory(device, buffer, memory, 0));
   VK(vkResetCommandBuffer(cb, 0));
   VK(vkBeginCommandBuffer(cb, &bi));
   vkCmdFillBuffer(cb, buffer, 0, bytes, 0x87654321);
   VK(vkEndCommandBuffer(cb));
   VK(held_submit(vkQueueSubmit, queue, &si));
   vkDestroyBuffer(device, buffer, NULL);
   vkFreeMemory(device, memory, NULL);
   CHECK(retired_calls == 1);
   r = vkQueueWaitIdle(queue); /* the stall timeout: the queue is lost */
   CHECK(r != VK_SUCCESS);
   *MARKER = seq;
   reap_retired();
   CHECK(retired_calls == 1);
   printf("lost queue: %d call(s) in all\n", retired_calls);

   printf("radv-import-retire: %s\n", failures ? "FAILED" : "passed");
   fflush(stdout);
   _exit(failures != 0); /* the lost queue's device is not torn down */
}
