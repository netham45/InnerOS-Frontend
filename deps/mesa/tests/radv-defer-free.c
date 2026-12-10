/* Host-model integration test for patch 0060. A marker spinner prevents the model's
 * synchronous completion from retiring the buffer while vkFreeMemory runs. */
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
#include "radv_queue.h"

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
static VkResult held_submit_at(PFN_vkQueueSubmit submit, VkQueue queue, const VkSubmitInfo *info, uint32_t marker_value)
{
   hold = marker_value;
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
static VkResult held_submit(PFN_vkQueueSubmit submit, VkQueue queue, const VkSubmitInfo *info)
{
   return held_submit_at(submit, queue, info, seq);
}
static uint32_t *load_spirv(const char *path, size_t *size)
{
   FILE *f = fopen(path, "rb");
   if (!f) return NULL;
   if (fseek(f, 0, SEEK_END)) { fclose(f); return NULL; }
   long length = ftell(f);
   if (length <= 0 || (length & 3) || fseek(f, 0, SEEK_SET)) { fclose(f); return NULL; }
   uint32_t *data = malloc((size_t)length);
   if (!data || fread(data, 1, (size_t)length, f) != (size_t)length) {
      free(data); fclose(f); return NULL;
   }
   fclose(f);
   *size = (size_t)length;
   return data;
}

int main(int argc, char **argv)
{
   if (argc != 4 && (argc != 5 || strcmp(argv[4], "--scratch-only"))) return 2;
   const bool scratch_only = argc == 5;
   void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   CHECK(lib);
   PFN_vkGetInstanceProcAddr gipa = dlsym(lib, "vk_icdGetInstanceProcAddr");
   CHECK(gipa);
   unsigned (*deferred_count)(void) = dlsym(lib, "ps5wl_host_deferred_count");
   CHECK(deferred_count);
   void (*host_poll)(void) = dlsym(lib, "ps5wl_host_poll");
   CHECK(host_poll);
   unsigned (*free_checks)(void) = dlsym(lib, "ps5wl_host_free_checks");
   CHECK(free_checks);
   bool (*deferred_contains)(uint64_t) = dlsym(lib, "ps5wl_host_deferred_contains");
   CHECK(deferred_contains);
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
   DEV(vkCreateShaderModule); DEV(vkDestroyShaderModule);
   DEV(vkCreatePipelineLayout); DEV(vkDestroyPipelineLayout);
   DEV(vkCreateComputePipelines); DEV(vkDestroyPipeline);
   DEV(vkCreateDescriptorSetLayout); DEV(vkDestroyDescriptorSetLayout);
   DEV(vkCreateDescriptorPool); DEV(vkDestroyDescriptorPool);
   DEV(vkAllocateDescriptorSets); DEV(vkUpdateDescriptorSets); DEV(vkCmdBindDescriptorSets);
   DEV(vkCmdBindPipeline); DEV(vkCmdDispatch);
   VkQueue queue;
   vkGetDeviceQueue(device, 0, 0, &queue);
   CHECK(mapped((const void *)MARKER) && *MARKER == 0);
   VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
   VkCommandPool pool;
   VK(vkCreateCommandPool(device, &pci, NULL, &pool));
   VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2};
   VkCommandBuffer cmds[2];
   VK(vkAllocateCommandBuffers(device, &cai, cmds));
   VkCommandBuffer cb = cmds[0];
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
   vkCmdFillBuffer(cb, buf, 0, bci.size, 0x12345678);
   VK(vkEndCommandBuffer(cb));
   void *address;
   VK(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &address));
   CHECK(mapped(address));
   if (scratch_only) {
      vkUnmapMemory(device, memory);
      vkDestroyBuffer(device, buf, NULL);
      vkFreeMemory(device, memory, NULL);
   } else {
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
   }

   /* The host model compiles the shaders and grows rings, though it never
    * executes their instructions. */
   VkDescriptorSetLayoutBinding binding = {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
      .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
   VkDescriptorSetLayoutCreateInfo dsci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = 1, .pBindings = &binding};
   VkDescriptorSetLayout set_layout;
   VK(vkCreateDescriptorSetLayout(device, &dsci, NULL, &set_layout));
   VkPipelineLayoutCreateInfo plci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1, .pSetLayouts = &set_layout};
   VkPipelineLayout pipeline_layout;
   VK(vkCreatePipelineLayout(device, &plci, NULL, &pipeline_layout));
   VkDescriptorPoolSize pool_size = {.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1};
   VkDescriptorPoolCreateInfo dpci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
      .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &pool_size};
   VkDescriptorPool desc_pool;
   VK(vkCreateDescriptorPool(device, &dpci, NULL, &desc_pool));
   VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = desc_pool, .descriptorSetCount = 1, .pSetLayouts = &set_layout};
   VkDescriptorSet set;
   VK(vkAllocateDescriptorSets(device, &dai, &set));
   VkBuffer scratch_output;
   bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
   VK(vkCreateBuffer(device, &bci, NULL, &scratch_output));
   vkGetBufferMemoryRequirements(device, scratch_output, &req);
   ai.allocationSize = req.size;
   VkDeviceMemory scratch_memory;
   VK(vkAllocateMemory(device, &ai, NULL, &scratch_memory));
   VK(vkBindBufferMemory(device, scratch_output, scratch_memory, 0));
   VkDescriptorBufferInfo dbi = {.buffer = scratch_output, .offset = 0, .range = VK_WHOLE_SIZE};
   VkWriteDescriptorSet update = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
      .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi};
   vkUpdateDescriptorSets(device, 1, &update, 0, NULL);
   VkPipeline pipelines[2];
   for (int shader = 0; shader < 2; shader++) {
      size_t bytes;
      uint32_t *spirv = load_spirv(argv[shader + 2], &bytes);
      CHECK(spirv);
      VkShaderModuleCreateInfo smci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                       .codeSize = bytes, .pCode = spirv};
      VkShaderModule module;
      VK(vkCreateShaderModule(device, &smci, NULL, &module));
      free(spirv);
      VkComputePipelineCreateInfo cp = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
          .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main"},
          .layout = pipeline_layout};
      VK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cp, NULL, &pipelines[shader]));
      vkDestroyShaderModule(device, module, NULL);
   }
   /* The host model compiles the shaders and grows rings even though it does
    * not execute their instructions. Observe RADV's actual ring BO, not an
    * unrelated deferred allocation or a guessed /proc mapping. */
   struct radv_queue *radv_queue = radv_queue_from_handle(queue);
   CHECK(!radv_queue->state.compute_scratch_bo);
   uint32_t previous = seq;
   uint64_t old_va = 0, old_id = 0, old_size = 0;
   unsigned before_growth = 0;
   for (int shader = 0; shader < 2; shader++) {
      VkCommandBuffer current = cmds[shader];
      VK(vkResetCommandBuffer(current, 0));
      VK(vkBeginCommandBuffer(current, &bi));
      vkCmdBindPipeline(current, VK_PIPELINE_BIND_POINT_COMPUTE, pipelines[shader]);
      vkCmdBindDescriptorSets(current, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout, 0, 1, &set, 0, NULL);
      vkCmdDispatch(current, 1, 1, 1);
      VK(vkEndCommandBuffer(current));
      si.pCommandBuffers = &cmds[shader];
      VK(held_submit_at(vkQueueSubmit, queue, &si, previous));
      struct radeon_winsys_bo *ring = radv_queue->state.compute_scratch_bo;
      CHECK(ring && ring->size && ring->obj_id);
      printf("scratch BO %c: id=%llu size=%llu va=%p deferred_count=%u\n",
             'A' + shader, (unsigned long long)ring->obj_id,
             (unsigned long long)ring->size, (void *)(uintptr_t)ring->va, deferred_count());
      CHECK(*MARKER == previous);
      if (!shader) {
         old_va = ring->va;
         old_id = ring->obj_id;
         old_size = ring->size;
         CHECK(mapped((void *)(uintptr_t)old_va));
         before_growth = deferred_count();
      } else {
         CHECK(ring->obj_id != old_id && ring->size > old_size);
         if (!mapped((void *)(uintptr_t)old_va)) {
            fprintf(stderr, "FAIL scratch BO %llu unmapped before marker retirement\n",
                    (unsigned long long)old_id);
            return 1;
         }
         CHECK(deferred_count() > before_growth);
         CHECK(deferred_contains(old_id));
      }
   }
   CHECK(mapped((void *)(uintptr_t)old_va));
   CHECK(deferred_count() > before_growth);
   printf("PASS scratch BO %llu retained until marker retirement\n", (unsigned long long)old_id);
   *MARKER = seq;
   VK(vkQueueWaitIdle(queue));
   si.pCommandBuffers = &cb;
   CHECK(deferred_count() == 0);
   CHECK(!mapped((void *)(uintptr_t)old_va));
   CHECK(!deferred_contains(old_id));
   CHECK(free_checks() > 0);
   printf("PASS host free outside submit_lock (%u checked)\n", free_checks());
   printf("PASS scratch BO %llu released after marker retirement\n", (unsigned long long)old_id);
   vkDestroyPipeline(device, pipelines[0], NULL);
   vkDestroyPipeline(device, pipelines[1], NULL);
   vkDestroyPipelineLayout(device, pipeline_layout, NULL);
   vkDestroyDescriptorPool(device, desc_pool, NULL);
   vkDestroyDescriptorSetLayout(device, set_layout, NULL);
   vkDestroyBuffer(device, scratch_output, NULL);
   vkFreeMemory(device, scratch_memory, NULL);
   if (scratch_only) return 0;
   bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
   VK(vkCreateBuffer(device, &bci, NULL, &buf));
   vkGetBufferMemoryRequirements(device, buf, &req);
   ai.allocationSize = req.size;
   VK(vkAllocateMemory(device, &ai, NULL, &memory));
   VK(vkBindBufferMemory(device, buf, memory, 0));
   VK(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &address));
   VK(vkResetCommandBuffer(cb, 0));
   VK(vkBeginCommandBuffer(cb, &bi));
   vkCmdFillBuffer(cb, buf, 0, bci.size, 0x87654321);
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
