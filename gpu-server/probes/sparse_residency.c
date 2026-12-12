/* SPDX-License-Identifier: MIT
 * Run on the Venus guest: sparse tiles on the PS5 GPU must distinguish
 * resident data from a zero-valued, nonresident image fetch. */
#include <vulkan/vulkan.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK(call) do { VkResult result_ = (call); if (result_ != VK_SUCCESS) { \
   fprintf(stderr, "%s failed: %d\n", #call, result_); return 1; } } while (0)

static uint32_t
memory_type(VkPhysicalDevice physical, uint32_t bits, VkMemoryPropertyFlags required)
{
   VkPhysicalDeviceMemoryProperties props;
   vkGetPhysicalDeviceMemoryProperties(physical, &props);
   for (uint32_t i = 0; i < props.memoryTypeCount; ++i)
      if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & required) == required)
         return i;
   fprintf(stderr, "no memory type for bits=0x%x flags=0x%x\n", bits, required);
   exit(2);
}

static uint32_t *
load_words(const char *path, size_t *bytes)
{
   FILE *file = fopen(path, "rb");
   if (!file) { perror(path); exit(2); }
   if (fseek(file, 0, SEEK_END)) { perror("shader seek"); exit(2); }
   long n = ftell(file);
   if (n <= 0 || (n & 3)) { fprintf(stderr, "invalid SPIR-V size %ld\n", n); exit(2); }
   rewind(file);
   uint32_t *data = malloc((size_t)n);
   if (!data || fread(data, 1, (size_t)n, file) != (size_t)n) {
      fprintf(stderr, "cannot read shader\n"); exit(2);
   }
   fclose(file);
   *bytes = (size_t)n;
   return data;
}

int
main(int argc, char **argv)
{
   if (argc != 2) { fprintf(stderr, "usage: %s sparse_residency.spv\n", argv[0]); return 2; }
   VkInstance instance;
   VkInstanceCreateInfo instance_info = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
   VK(vkCreateInstance(&instance_info, NULL, &instance));
   uint32_t nphys = 0;
   VK(vkEnumeratePhysicalDevices(instance, &nphys, NULL));
   if (!nphys) { fprintf(stderr, "no Vulkan physical device\n"); return 1; }
   VkPhysicalDevice *devices = calloc(nphys, sizeof(*devices));
   VK(vkEnumeratePhysicalDevices(instance, &nphys, devices));
   VkPhysicalDevice physical = devices[0];
   free(devices);
   VkPhysicalDeviceFeatures available;
   VkPhysicalDeviceProperties properties;
   vkGetPhysicalDeviceFeatures(physical, &available);
   vkGetPhysicalDeviceProperties(physical, &properties);
   printf("sparseBinding=%u sparseResidencyImage2D=%u sparseResidencyBuffer=%u "
          "shaderResourceResidency=%u residencyNonResidentStrict=%u\n",
          available.sparseBinding, available.sparseResidencyImage2D,
          available.sparseResidencyBuffer, available.shaderResourceResidency,
          properties.sparseProperties.residencyNonResidentStrict);
   if (!available.sparseBinding || !available.sparseResidencyImage2D ||
       !available.sparseResidencyBuffer || !available.shaderResourceResidency ||
       !properties.sparseProperties.residencyNonResidentStrict)
      return 1;

   uint32_t nqueues = 0;
   vkGetPhysicalDeviceQueueFamilyProperties(physical, &nqueues, NULL);
   VkQueueFamilyProperties *families = calloc(nqueues, sizeof(*families));
   vkGetPhysicalDeviceQueueFamilyProperties(physical, &nqueues, families);
   uint32_t family = nqueues;
   for (uint32_t i = 0; i < nqueues; ++i)
      if ((families[i].queueFlags & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_SPARSE_BINDING_BIT)) ==
          (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_SPARSE_BINDING_BIT)) { family = i; break; }
   free(families);
   if (family == nqueues) { fprintf(stderr, "no compute+sparse queue\n"); return 1; }
   const float priority = 1.0f;
   VkDeviceQueueCreateInfo queue_info = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority };
   VkPhysicalDeviceFeatures enabled = { .sparseBinding = VK_TRUE, .sparseResidencyImage2D = VK_TRUE,
      .sparseResidencyBuffer = VK_TRUE, .shaderResourceResidency = VK_TRUE };
   VkDeviceCreateInfo device_info = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info, .pEnabledFeatures = &enabled };
   VkDevice device;
   VK(vkCreateDevice(physical, &device_info, NULL, &device));
   VkQueue queue;
   vkGetDeviceQueue(device, family, 0, &queue);

   uint32_t nformats = 0;
   vkGetPhysicalDeviceSparseImageFormatProperties(physical, VK_FORMAT_R32_UINT,
      VK_IMAGE_TYPE_2D, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
      VK_IMAGE_TILING_OPTIMAL, &nformats, NULL);
   VkSparseImageFormatProperties format = {0};
   if (nformats) {
      VkSparseImageFormatProperties *formats = calloc(nformats, sizeof(*formats));
      vkGetPhysicalDeviceSparseImageFormatProperties(physical, VK_FORMAT_R32_UINT,
         VK_IMAGE_TYPE_2D, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
         VK_IMAGE_TILING_OPTIMAL, &nformats, formats);
      for (uint32_t i = 0; i < nformats; ++i)
         if (formats[i].aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) { format = formats[i]; break; }
      free(formats);
   }
   if (!format.imageGranularity.width || !format.imageGranularity.height) {
      fprintf(stderr, "no sparse R32_UINT 2D image format\n"); return 1;
   }
   VkExtent3D tile = format.imageGranularity;
   VkImageCreateInfo image_info = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .flags = VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT,
      .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R32_UINT,
      .extent = { 4 * tile.width, 2 * tile.height, 1 }, .mipLevels = 1, .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
   VkImage image;
   VK(vkCreateImage(device, &image_info, NULL, &image));
   uint32_t nreq = 0;
   vkGetImageSparseMemoryRequirements(device, image, &nreq, NULL);
   VkSparseImageMemoryRequirements *sreq = calloc(nreq, sizeof(*sreq));
   vkGetImageSparseMemoryRequirements(device, image, &nreq, sreq);
   bool tiled = false;
   for (uint32_t i = 0; i < nreq; ++i)
      if ((sreq[i].formatProperties.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) &&
          sreq[i].imageMipTailFirstLod > 0) tiled = true;
   free(sreq);
   if (!tiled) { fprintf(stderr, "image mip 0 has no individually bindable tiles\n"); return 1; }
   VkMemoryRequirements memreq;
   vkGetImageMemoryRequirements(device, image, &memreq);
   VkDeviceSize block = (VkDeviceSize)tile.width * tile.height * 4;
   if (block < memreq.alignment) block = memreq.alignment;
   block = (block + memreq.alignment - 1) / memreq.alignment * memreq.alignment;
   VkMemoryAllocateInfo alloc = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = 4 * block,
      .memoryTypeIndex = memory_type(physical, memreq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
   VkDeviceMemory memory;
   VK(vkAllocateMemory(device, &alloc, NULL, &memory));
   VkBuffer sparse_buffer;
   VkBufferCreateInfo sparse_info = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT,
      .size = 2 * 65536, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
   VK(vkCreateBuffer(device, &sparse_info, NULL, &sparse_buffer));
   VkMemoryRequirements sparse_req;
   vkGetBufferMemoryRequirements(device, sparse_buffer, &sparse_req);
   if (sparse_req.alignment > sparse_info.size / 2) {
      vkDestroyBuffer(device, sparse_buffer, NULL);
      sparse_info.size = 2 * sparse_req.alignment;
      VK(vkCreateBuffer(device, &sparse_info, NULL, &sparse_buffer));
      vkGetBufferMemoryRequirements(device, sparse_buffer, &sparse_req);
   }
   VkMemoryAllocateInfo sparse_alloc = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = sparse_req.alignment,
      .memoryTypeIndex = memory_type(physical, sparse_req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
   VkDeviceMemory sparse_memory;
   VK(vkAllocateMemory(device, &sparse_alloc, NULL, &sparse_memory));
   VkSparseMemoryBind sparse_page = { .resourceOffset = 0,
      .size = sparse_req.alignment, .memory = sparse_memory };
   VkSparseBufferMemoryBindInfo sparse_binding = {
      .buffer = sparse_buffer, .bindCount = 1, .pBinds = &sparse_page };
   VkSparseImageMemoryBind tiles[4];
   for (uint32_t i = 0; i < 4; ++i) {
      tiles[i] = (VkSparseImageMemoryBind){ .subresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0 },
         .offset = { (int32_t)(i % 2 * tile.width), (int32_t)(i / 2 * tile.height), 0 },
         .extent = tile, .memory = memory, .memoryOffset = i * block };
   }
   VkSparseImageMemoryBindInfo image_bind = { .image = image, .bindCount = 4, .pBinds = tiles };
   VkBindSparseInfo bind = { .sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO,
      .bufferBindCount = 1, .pBufferBinds = &sparse_binding,
      .imageBindCount = 1, .pImageBinds = &image_bind };
   VkFence fence;
   VkFenceCreateInfo fence_info = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
   VK(vkCreateFence(device, &fence_info, NULL, &fence));
   VK(vkQueueBindSparse(queue, 1, &bind, fence));
   VK(vkWaitForFences(device, 1, &fence, VK_TRUE, 2000000000ULL));
   VK(vkResetFences(device, 1, &fence));

   VkBuffer result_buffer;
   VkBufferCreateInfo buffer_info = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = 5 * sizeof(uint32_t), .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
   VK(vkCreateBuffer(device, &buffer_info, NULL, &result_buffer));
   VkMemoryRequirements result_req;
   vkGetBufferMemoryRequirements(device, result_buffer, &result_req);
   VkMemoryAllocateInfo result_alloc = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = result_req.size,
      .memoryTypeIndex = memory_type(physical, result_req.memoryTypeBits,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
   VkDeviceMemory result_memory;
   VK(vkAllocateMemory(device, &result_alloc, NULL, &result_memory));
   VK(vkBindBufferMemory(device, result_buffer, result_memory, 0));
   uint32_t *result;
   VK(vkMapMemory(device, result_memory, 0, VK_WHOLE_SIZE, 0, (void **)&result));
   for (uint32_t i = 0; i < 5; ++i) result[i] = ~0u;

   VkImageView view;
   VkImageViewCreateInfo view_info = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R32_UINT,
      .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
   VK(vkCreateImageView(device, &view_info, NULL, &view));
   VkSampler sampler;
   VkSamplerCreateInfo sampler_info = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
      .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .maxLod = 1.0f };
   VK(vkCreateSampler(device, &sampler_info, NULL, &sampler));
   VkDescriptorSetLayoutBinding bindings[4] = {
      { 0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
      { 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
      { 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
      { 3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL } };
   VkDescriptorSetLayout layout;
   VkDescriptorSetLayoutCreateInfo layout_info = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = 4, .pBindings = bindings };
   VK(vkCreateDescriptorSetLayout(device, &layout_info, NULL, &layout));
   VkDescriptorPoolSize sizes[3] = {
      { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1 }, { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 },
      { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 } };
   VkDescriptorPool pool;
   VkDescriptorPoolCreateInfo pool_info = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
      .maxSets = 1, .poolSizeCount = 3, .pPoolSizes = sizes };
   VK(vkCreateDescriptorPool(device, &pool_info, NULL, &pool));
   VkDescriptorSet set;
   VkDescriptorSetAllocateInfo set_info = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &layout };
   VK(vkAllocateDescriptorSets(device, &set_info, &set));
   VkDescriptorImageInfo storage = { .imageView = view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
   VkDescriptorImageInfo sampled = { .sampler = sampler, .imageView = view,
                                      .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
   VkDescriptorBufferInfo result_descriptor = { .buffer = result_buffer, .range = VK_WHOLE_SIZE };
   VkDescriptorBufferInfo sparse_descriptor = { .buffer = sparse_buffer, .range = VK_WHOLE_SIZE };
   VkWriteDescriptorSet writes[4] = {
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &storage },
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &sampled },
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 2,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &result_descriptor },
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 3,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &sparse_descriptor } };
   vkUpdateDescriptorSets(device, 4, writes, 0, NULL);

   VkPushConstantRange push = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 2 * sizeof(int32_t) };
   VkPipelineLayout pipeline_layout;
   VkPipelineLayoutCreateInfo pipeline_layout_info = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1, .pSetLayouts = &layout,
      .pushConstantRangeCount = 1, .pPushConstantRanges = &push };
   VK(vkCreatePipelineLayout(device, &pipeline_layout_info, NULL, &pipeline_layout));
   size_t shader_bytes;
   uint32_t *shader_words = load_words(argv[1], &shader_bytes);
   VkShaderModule shader;
   VkShaderModuleCreateInfo shader_info = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = shader_bytes, .pCode = shader_words };
   VK(vkCreateShaderModule(device, &shader_info, NULL, &shader));
   free(shader_words);
   VkComputePipelineCreateInfo pipeline_info = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                 .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader, .pName = "main" },
      .layout = pipeline_layout };
   VkPipeline pipeline;
   VK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &pipeline));
   VkCommandPool command_pool;
   VkCommandPoolCreateInfo cmd_pool_info = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .queueFamilyIndex = family };
   VK(vkCreateCommandPool(device, &cmd_pool_info, NULL, &command_pool));
   VkCommandBuffer command;
   VkCommandBufferAllocateInfo cmd_info = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = command_pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
   VK(vkAllocateCommandBuffers(device, &cmd_info, &command));
   VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
   VK(vkBeginCommandBuffer(command, &begin));
   VkImageMemoryBarrier image_barrier = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = image, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
   vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &image_barrier);
   vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
   vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE,
      pipeline_layout, 0, 1, &set, 0, NULL);
   int32_t params[2] = { (int32_t)(2 * tile.width), 0 };
   vkCmdPushConstants(command, pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), params);
   vkCmdDispatch(command, 1, 1, 1);
   VkMemoryBarrier barrier = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT };
   vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
   params[1] = 1;
   vkCmdPushConstants(command, pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), params);
   vkCmdDispatch(command, 1, 1, 1);
   VkMemoryBarrier result_barrier = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT };
   vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &result_barrier, 0, NULL, 0, NULL);
   params[0] = (int32_t)(sparse_req.alignment / sizeof(uint32_t));
   params[1] = 2;
   vkCmdPushConstants(command, pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), params);
   vkCmdDispatch(command, 1, 1, 1);
   VK(vkEndCommandBuffer(command));
   VkSubmitInfo submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = 1, .pCommandBuffers = &command };
   VK(vkQueueSubmit(queue, 1, &submit, fence));
   VK(vkWaitForFences(device, 1, &fence, VK_TRUE, 2000000000ULL));
   printf("bound=0x%08" PRIx32 " resident=%u; image_unbound=0x%08" PRIx32
          " resident=%u; buffer_unbound=0x%08" PRIx32 " sparseResidencyBuffer=%u\n",
      result[0], result[2], result[1], result[3], result[4], available.sparseResidencyBuffer);
   bool pass = result[0] == 0x12345678u && result[2] == 1 &&
               result[1] == 0 && result[3] == 0 && result[4] == 0;
   printf("sparse residency %s\n", pass ? "PASS" : "FAIL");
   return pass ? 0 : 1;
}
