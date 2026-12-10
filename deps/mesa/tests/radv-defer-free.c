/* Host-model integration test for patch 0060. A marker spinner prevents the model's
 * synchronous completion from retiring the buffer while vkFreeMemory runs. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#define MARKER ((volatile uint32_t *)((2ull << 32) + (16u << 20)))
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)
#define VK(call) do { VkResult r = (call); if (r != VK_SUCCESS) { fprintf(stderr, "FAIL line %d: %s = %d\n", __LINE__, #call, r); return 1; } } while (0)

static bool mapped(const void *p)
{
   FILE *f = fopen("/proc/self/maps", "r");
   char line[512], perm[8];
   unsigned long lo, hi;
   bool found = false;
   if (!f) return false;
   while (fgets(line, sizeof(line), f))
      if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perm) == 3 && (uintptr_t)p >= lo && (uintptr_t)p < hi && perm[0] == 'r')
         found = true;
   fclose(f);
   return found;
}
static volatile int spinning;
static volatile uint32_t hold;
static void *spin(void *unused)
{
   (void)unused;
   while (spinning) *MARKER = hold;
   return NULL;
}
static uint32_t seq;
static VkResult held_submit(PFN_vkQueueSubmit submit, VkQueue queue, const VkSubmitInfo *info)
{
   hold = seq;
   spinning = 1;
   pthread_t thread;
   if (pthread_create(&thread, NULL, spin, NULL)) return VK_ERROR_OUT_OF_HOST_MEMORY;
   VkResult result = submit(queue, 1, info, VK_NULL_HANDLE);
   usleep(200000);
   spinning = 0;
   pthread_join(thread, NULL);
   *MARKER = hold;
   seq++;
   return result;
}
int main(int argc, char **argv)
{
   if (argc != 2) return 2;
   void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   CHECK(lib);
   PFN_vkGetInstanceProcAddr gipa = dlsym(lib, "vk_icdGetInstanceProcAddr");
   CHECK(gipa);
   unsigned (*deferred_count)(void) = dlsym(lib, "ps5wl_host_deferred_count");
   CHECK(deferred_count);
   void (*host_poll)(void) = dlsym(lib, "ps5wl_host_poll");
   CHECK(host_poll);
   uint32_t version = 5;
   VkResult (*negotiate)(uint32_t *) = dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
   CHECK(negotiate);
   VK(negotiate(&version));
   PFN_vkCreateInstance create_instance = (void *)gipa(NULL, "vkCreateInstance");
   VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
   VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   VkInstance instance;
   VK(create_instance(&ici, NULL, &instance));
   PFN_vkEnumeratePhysicalDevices enumerate = (void *)gipa(instance, "vkEnumeratePhysicalDevices");
   PFN_vkGetPhysicalDeviceMemoryProperties properties = (void *)gipa(instance, "vkGetPhysicalDeviceMemoryProperties");
   PFN_vkCreateDevice create_device = (void *)gipa(instance, "vkCreateDevice");
   uint32_t count = 1;
   VkPhysicalDevice pd;
   VkResult r = enumerate(instance, &count, &pd);
   CHECK((r == VK_SUCCESS || r == VK_INCOMPLETE) && count);
   VkPhysicalDeviceMemoryProperties props;
   properties(pd, &props);
   float priority = 1;
   VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &priority};
   VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
   VkDevice device;
   VK(create_device(pd, &dci, NULL, &device));
   PFN_vkGetDeviceProcAddr gdpa = (void *)gipa(instance, "vkGetDeviceProcAddr");
#define DEV(n) PFN_##n n = (void *)gdpa(device, #n)
   DEV(vkGetDeviceQueue); DEV(vkCreateCommandPool); DEV(vkAllocateCommandBuffers);
   DEV(vkBeginCommandBuffer); DEV(vkEndCommandBuffer); DEV(vkResetCommandBuffer); DEV(vkQueueSubmit);
   DEV(vkQueueWaitIdle); DEV(vkAllocateMemory); DEV(vkFreeMemory); DEV(vkMapMemory);
   DEV(vkUnmapMemory); DEV(vkCreateBuffer); DEV(vkDestroyBuffer); DEV(vkCmdFillBuffer);
   DEV(vkGetBufferMemoryRequirements); DEV(vkBindBufferMemory);
   VkQueue queue;
   vkGetDeviceQueue(device, 0, 0, &queue);
   CHECK(mapped((const void *)MARKER) && *MARKER == 0);
   VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
   VkCommandPool pool;
   VK(vkCreateCommandPool(device, &pci, NULL, &pool));
   VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   VkCommandBuffer cb;
   VK(vkAllocateCommandBuffers(device, &cai, &cb));
   VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   VK(vkBeginCommandBuffer(cb, &bi));
   VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
   VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 1 << 20, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
   VkBuffer buf;
   VK(vkCreateBuffer(device, &bci, NULL, &buf));
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(device, buf, &req);
   uint32_t type = UINT32_MAX;
   for (uint32_t i = 0; i < props.memoryTypeCount; i++)
      if ((req.memoryTypeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) { type = i; break; }
   CHECK(type != UINT32_MAX);
   VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type};
   VkDeviceMemory memory;
   VK(vkAllocateMemory(device, &ai, NULL, &memory));
   VK(vkBindBufferMemory(device, buf, memory, 0));
   vkCmdFillBuffer(cb, buf, 0, VK_WHOLE_SIZE, 0x12345678);
   VK(vkEndCommandBuffer(cb));
   void *address;
   VK(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &address));
   CHECK(mapped(address));
   VK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
   seq++;
   CHECK(*MARKER == seq);
   VK(vkQueueWaitIdle(queue));
   VK(held_submit(vkQueueSubmit, queue, &si));
   CHECK(*MARKER == seq - 1);
   vkUnmapMemory(device, memory);
   vkDestroyBuffer(device, buf, NULL);
   vkFreeMemory(device, memory, NULL);
   CHECK(deferred_count() > 0);
   CHECK(mapped(address));
   *MARKER = seq;
   VK(vkQueueWaitIdle(queue));
   CHECK(!mapped(address));
   CHECK(deferred_count() == 0);
   printf("PASS deferred free until marker retirement\n");

   VK(vkCreateBuffer(device, &bci, NULL, &buf));
   vkGetBufferMemoryRequirements(device, buf, &req);
   ai.allocationSize = req.size;
   VK(vkAllocateMemory(device, &ai, NULL, &memory));
   VK(vkBindBufferMemory(device, buf, memory, 0));
   VK(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &address));
   VK(vkResetCommandBuffer(cb, 0));
   VK(vkBeginCommandBuffer(cb, &bi));
   vkCmdFillBuffer(cb, buf, 0, VK_WHOLE_SIZE, 0x87654321);
   VK(vkEndCommandBuffer(cb));
   CHECK(mapped(address));
   VK(held_submit(vkQueueSubmit, queue, &si));
   vkUnmapMemory(device, memory);
   vkDestroyBuffer(device, buf, NULL);
   vkFreeMemory(device, memory, NULL);
   CHECK(mapped(address));
   CHECK(deferred_count() > 0);
   r = vkQueueWaitIdle(queue);
   CHECK(r != VK_SUCCESS);
   *MARKER = seq;
   host_poll();
   CHECK(mapped(address));
   CHECK(deferred_count() > 0);
   printf("PASS lost queue retains deferred memory\n");
   return 0;
}
