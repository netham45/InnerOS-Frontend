#ifndef PS5WL_GPUD_DIRECT_H
#define PS5WL_GPUD_DIRECT_H

#include <stdbool.h>
#include <stdint.h>

/* Only the in-process render connection may set this flag. It is not a guest
 * Vulkan flag or a flag accepted by the public render socket. */

#define GPUD_DIRECT_CONTEXT_FLAG (UINT32_C(1) << 31)
#define GPUD_DIRECT_PAGE 16384u
/* VK_MEMORY_ALLOCATE_ZERO_INITIALIZE_BIT_EXT. Stock vkr's pinned Vulkan
 * headers predate the name; the PS5 RADV it dispatches to supports the bit. */
#define GPUD_DIRECT_ZERO_INITIALIZE_BIT 0x00000008u
/* FD-backed blobs pad their backing object to the host granule without
 * changing the logical size reported to the renderer or Vulkan guest. */
static inline uint64_t gpud_blob_fd_span(uint64_t size)
{
    return (size + GPUD_DIRECT_PAGE - 1) & ~(uint64_t)(GPUD_DIRECT_PAGE - 1);
}

static inline bool gpud_direct_aligned_size(uint64_t size)
{
    return size && !(size & (GPUD_DIRECT_PAGE - 1));
}

static inline bool gpud_direct_route(bool enabled, bool visible_coherent, bool external,
                                     bool replay, bool address32, uint64_t size)
{
    return enabled && visible_coherent && !external && !replay && !address32 &&
           gpud_direct_aligned_size(size);
}


static inline bool gpud_direct_blob_matches(uint64_t size, uint64_t alloc_size, uint32_t flags)
{
    return flags == 1 && gpud_direct_aligned_size(size) && size == alloc_size;
}

/* The PS5 RADV memory table enumerates the unrestricted type first, then any
 * address32-only alias with the same heap and property bits. */
static inline bool gpud_direct_any_duplicate(uint32_t flags, uint32_t heap,
                                             uint32_t other_flags, uint32_t other_heap)
{
    return flags == other_flags && heap == other_heap;
}

bool gpud_direct_available(void);
void *gpud_direct_export(uint64_t memory, uint64_t size, uint64_t *handle);
void gpud_direct_drop(void *hold);

#endif
