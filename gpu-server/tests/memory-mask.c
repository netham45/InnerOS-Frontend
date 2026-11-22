#include "memory_mask.h"
#include <assert.h>
#include <stdio.h>
int main(void)
{
    VkPhysicalDeviceMemoryProperties p = {.memoryTypeCount = 3};
    for (unsigned i = 0; i < 3; i++) {
        p.memoryTypes[i].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        p.memoryTypes[i].heapIndex = i;
    }
    VkMemoryPropertyFlags original = p.memoryTypes[0].propertyFlags;
    gpud_mask_memory_types(&p, 1);
    assert(p.memoryTypes[0].propertyFlags == original);
    assert(p.memoryTypes[1].propertyFlags == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    assert(p.memoryTypes[2].propertyFlags == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    assert(p.memoryTypes[1].heapIndex == 1);
    gpud_mask_memory_types(&p, 0);
    assert(p.memoryTypes[0].propertyFlags == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    /* A PS5 host-pointer-importable image permits type 5 alone. Keep its
     * host allocation index and visibility while making the shared GDDR6
     * heap honestly DEVICE_LOCAL to guest WSI. */
    VkPhysicalDeviceMemoryProperties unified = {
        .memoryTypeCount = 11, .memoryHeapCount = 2,
    };
    unified.memoryHeaps[1].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
    unified.memoryTypes[0] = (VkMemoryType){VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 1};
    unified.memoryTypes[5] = (VkMemoryType){VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0};
    gpud_mask_memory_types(&unified, 1u << 5);
    gpud_ps5_unified_import_types(&unified, 1u << 5);
    assert(unified.memoryTypes[5].propertyFlags ==
           (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT));
    assert(unified.memoryTypes[5].heapIndex == 0);
    assert(unified.memoryHeaps[0].flags == VK_MEMORY_HEAP_DEVICE_LOCAL_BIT);
    assert(unified.memoryTypes[0].propertyFlags == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    assert((unified.memoryTypes[5].propertyFlags &
            (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) ==
           (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT));
    uint32_t wsi_selected = UINT32_MAX;
    for (uint32_t i = 0; i < unified.memoryTypeCount; ++i)
        if ((0x20u & (1u << i)) &&
            (unified.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            wsi_selected = i;
            break;
        }
    assert(wsi_selected == 5); /* exact PS5 external image mask */
    puts("memory-mask: importable first type preserved; fake second type hidden PASS");
    return 0;
}
