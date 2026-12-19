/* The three guest-side commands of the ring bench (tests/venus-ring-bench.c), encoded by the Venus driver's generated encoders into a caller's 4 KiB buffer; built against
 * the driver's headers (meson option venus_driver_dir) with the shim of tests/venus-driver-shim, the encoder a plain byte buffer. */
#include "vn_cs.h"
#include "vn_ring.h"
#include "vn_protocol_driver_defines.h"
#include "vn_protocol_driver_structs.h"
#include "vn_protocol_driver_descriptor_set.h"
#include "vn_protocol_driver_descriptor_pool.h"
#include "enc.h"
#define H(T, v) ((T)(uintptr_t)(v))
size_t enc_alloc(uint8_t *buf, uint64_t dev, uint64_t pool, uint64_t layout, uint64_t set)
{
   VkDescriptorSetLayout l = H(VkDescriptorSetLayout, layout);
   VkDescriptorSetAllocateInfo info = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = H(VkDescriptorPool, pool),
      .descriptorSetCount = 1, .pSetLayouts = &l };
   VkDescriptorSet s = H(VkDescriptorSet, set);
   struct vn_cs_encoder e = { .data = buf, .cap = 4096 };
   vn_encode_vkAllocateDescriptorSets(&e, 0, H(VkDevice, dev), &info, &s);
   return e.len;
}
size_t enc_reset(uint8_t *buf, uint64_t dev, uint64_t pool)
{
   struct vn_cs_encoder e = { .data = buf, .cap = 4096 };
   vn_encode_vkResetDescriptorPool(&e, 0, H(VkDevice, dev), H(VkDescriptorPool, pool), 0);
   return e.len;
}
/* kind 0: one UBO; 1: UBO + 2 combined image samplers (3 writes); 2: 4 sampled images (1 write, count 4) */
size_t enc_update(uint8_t *buf, uint64_t dev, uint64_t set, unsigned kind, uint64_t res)
{
   VkDescriptorBufferInfo bi = { .buffer = H(VkBuffer, 700 + (res & 7)), .offset = 256, .range = 1024 };
   VkDescriptorImageInfo ii[4];
   for (int i = 0; i < 4; i++) ii[i] = (VkDescriptorImageInfo){ .sampler = H(VkSampler, 800 + i + (res & 7)), .imageView = H(VkImageView, 900 + i + (res & 7)), .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
   VkWriteDescriptorSet w[3] = {0};
   unsigned n = 0;
   if (kind == 0 || kind == 1) {
      w[n] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = H(VkDescriptorSet, set), .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi };
      n++;
   }
   if (kind == 1) {
      for (int i = 0; i < 2; i++) {
         w[n] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = H(VkDescriptorSet, set), .dstBinding = 1 + i, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[i] };
         n++;
      }
   }
   if (kind == 2) {
      w[n] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = H(VkDescriptorSet, set), .dstBinding = 0, .descriptorCount = 4,
         .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = ii };
      n++;
   }
   struct vn_cs_encoder e = { .data = buf, .cap = 4096 };
   vn_encode_vkUpdateDescriptorSets(&e, 0, H(VkDevice, dev), n, w, 0, NULL);
   return e.len;
}
