#ifndef GPUD_MEMORY_MASK_H
#define GPUD_MEMORY_MASK_H
#include "venus-protocol/vulkan.h"
static inline void gpud_mask_memory_types(VkPhysicalDeviceMemoryProperties *p, uint32_t bits)
{
    for (uint32_t i = 0; i < p->memoryTypeCount; i++) {
        if (!(bits & (1u << i))) {
            p->memoryTypes[i].propertyFlags &= ~(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
            p->memoryTypes[i].propertyFlags |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        }
    }
}
/* PS5's GDDR6 is unified and the host-pointer-importable type is GPU
 * accessible, although the host RADV calls its system heap nonlocal. Venus
 * exports dma-buf/SHM images only through these host-pointer types; a guest
 * WSI image requiring DEVICE_LOCAL must be able to choose the same real
 * allocation, with the unchanged host memoryTypeIndex. Match the heap flag
 * mandated by Vulkan whenever a type is advertised DEVICE_LOCAL. */
static inline void gpud_ps5_unified_import_types(VkPhysicalDeviceMemoryProperties *p,
                                                  uint32_t importable_bits)
{
    for (uint32_t i = 0; i < p->memoryTypeCount; i++) {
        if (!(importable_bits & (1u << i))) continue;
        VkMemoryType *type = &p->memoryTypes[i];
        if (!(type->propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ||
            type->heapIndex >= p->memoryHeapCount) continue;
        type->propertyFlags |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        p->memoryHeaps[type->heapIndex].flags |= VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
    }
}
#endif
