#ifndef PS5WL_ZC_DESC_H
#define PS5WL_ZC_DESC_H
/* The 23-word scanout image descriptor gpud exports (SCANOUT_EXPORT words
 * after the handle) and every check the compositor applies before it maps any
 * physical address. Pure: shared by zc_scanout.c and the host/native tests. */
#include <stddef.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#define PS5_ZC_DESC_WORDS 23u
#define PS5_ZC_MOD_INVALID UINT64_C(0x00ffffffffffffff) /* DRM_FORMAT_MOD_INVALID */
enum {
    PS5_ZC_PHYS = 0, PS5_ZC_EXTENT = 2, PS5_ZC_ALIGNMENT = 4,
    PS5_ZC_WIDTH = 5, PS5_ZC_HEIGHT = 6, PS5_ZC_DEPTH = 7,
    PS5_ZC_MIPS = 8, PS5_ZC_LAYERS = 9, PS5_ZC_SAMPLES = 10,
    PS5_ZC_FORMAT = 11, PS5_ZC_USAGE = 12, PS5_ZC_FLAGS = 13,
    PS5_ZC_TILING = 14, PS5_ZC_MODIFIER = 15, PS5_ZC_PLANES = 17,
    PS5_ZC_PLANE0_STRIDE = 18, PS5_ZC_PLANE0_OFFSET = 19,
    PS5_ZC_IMAGE_FLAGS = 22,
};

static inline uint64_t ps5_zc_words64(const uint32_t *words) {
    return (uint64_t)words[0] | ((uint64_t)words[1] << 32);
}

/* The image rules both 3D kinds share: sampled, optimal-tiled, aliasable,
 * single-plane RGBA8/BGRA8 of exactly width x height. */
static inline unsigned ps5_zc_desc_check_tiled(const uint32_t *desc, uint32_t width, uint32_t height) {
    const uint32_t alignment = desc[PS5_ZC_ALIGNMENT];
    if (desc[PS5_ZC_WIDTH] != width || desc[PS5_ZC_HEIGHT] != height) return 2;
    if (alignment < 0x4000 || alignment > 0x200000 || (alignment & (alignment - 1))) return 3;
    if (desc[PS5_ZC_FORMAT] != VK_FORMAT_R8G8B8A8_UNORM &&
            desc[PS5_ZC_FORMAT] != VK_FORMAT_B8G8R8A8_UNORM) return 5;
    if (desc[PS5_ZC_TILING] != VK_IMAGE_TILING_OPTIMAL) return 6;
    if (!(desc[PS5_ZC_USAGE] & VK_IMAGE_USAGE_SAMPLED_BIT)) return 7;
    if (!(desc[PS5_ZC_FLAGS] & VK_IMAGE_CREATE_ALIAS_BIT)) return 8;
    if (desc[PS5_ZC_PLANES] != 1) return 9;
    if (ps5_zc_words64(desc + PS5_ZC_MODIFIER) != PS5_ZC_MOD_INVALID) return 10;
    if (desc[PS5_ZC_DEPTH] != 1 || desc[PS5_ZC_MIPS] != 1 || desc[PS5_ZC_LAYERS] != 1 ||
            desc[PS5_ZC_SAMPLES] != VK_SAMPLE_COUNT_1_BIT) return 12;
    return 0;
}

/* 0 when the descriptor describes such an image in one 16 KiB-granular extent
 * of direct memory; otherwise a reason code (1-based, for logs). */
static inline unsigned ps5_zc_desc_check(const uint32_t *desc, uint32_t width, uint32_t height) {
    const uint64_t physical = ps5_zc_words64(desc + PS5_ZC_PHYS);
    const uint64_t extent = ps5_zc_words64(desc + PS5_ZC_EXTENT);
    if (physical > INT64_MAX || extent > INT64_MAX || extent > SIZE_MAX || !extent ||
            physical > (uint64_t)INT64_MAX - extent) return 1;
    if ((physical & 0x3fff) || (extent & 0x3fff)) return 4;
    if (!(desc[PS5_ZC_IMAGE_FLAGS] & 1u)) return 11;
    return ps5_zc_desc_check_tiled(desc, width, height);
}

/* The same image on guest pages that are not one physical extent: words 0..3
 * are the address and bytes of gpud's mapping of them. The live ticket's
 * window must equal words 0..3, as for a dumb window. */
#define PS5_ZC_IMAGE_STORAGE_WINDOW 8u
static inline int ps5_zc_desc_is_storage(const uint32_t *desc) {
    return desc[PS5_ZC_IMAGE_FLAGS] == PS5_ZC_IMAGE_STORAGE_WINDOW;
}
static inline unsigned ps5_zc_desc_check_storage(const uint32_t *desc, uint32_t width, uint32_t height) {
    const uint64_t window = ps5_zc_words64(desc + PS5_ZC_PHYS);
    const uint64_t extent = ps5_zc_words64(desc + PS5_ZC_EXTENT);
    const unsigned bad = ps5_zc_desc_check_tiled(desc, width, height);
    if (bad) return bad;
    if (!window || !extent || extent > SIZE_MAX || window > UINTPTR_MAX - extent) return 1;
    if ((window & (desc[PS5_ZC_ALIGNMENT] - 1)) || (extent & 0x3fff)) return 4;
    return 0;
}

/* A dumb (2D) scanout descriptor: words 0..3 are the VA and bytes of a window
 * gpud already mapped over the guest's own pixels (image-flags bit 1), shown
 * as a LINEAR sampled image whose row pitch is the guest stride. 0 when valid,
 * else a reason (1-based). The compositor additionally requires the live gpud
 * ticket's window to equal words 0..3 before it touches the address. */
#define PS5_ZC_IMAGE_DUMB_WINDOW 2u
#define PS5_ZC_IMAGE_BLOB_WINDOW 4u
static inline int ps5_zc_desc_is_blob(const uint32_t *desc) {
    return desc[PS5_ZC_IMAGE_FLAGS] == PS5_ZC_IMAGE_BLOB_WINDOW;
}
static inline unsigned ps5_zc_desc_check_blob(const uint32_t *desc, uint32_t width, uint32_t height) {
    const uint64_t window = ps5_zc_words64(desc + PS5_ZC_PHYS);
    const uint64_t extent = ps5_zc_words64(desc + PS5_ZC_EXTENT);
    const uint32_t stride = desc[PS5_ZC_PLANE0_STRIDE], offset = desc[PS5_ZC_PLANE0_OFFSET];
    if (!window || (window & 0x3fff) || !extent || (extent & 0x3fff) || extent > SIZE_MAX ||
        window > UINTPTR_MAX - extent) return 1;
    if (desc[PS5_ZC_WIDTH] != width || desc[PS5_ZC_HEIGHT] != height) return 2;
    if (desc[PS5_ZC_ALIGNMENT] != 0x4000) return 3;
    if (desc[PS5_ZC_FORMAT] != VK_FORMAT_B8G8R8A8_UNORM) return 5;
    if (desc[PS5_ZC_TILING] != VK_IMAGE_TILING_LINEAR) return 6;
    if (!(desc[PS5_ZC_USAGE] & VK_IMAGE_USAGE_SAMPLED_BIT)) return 7;
    if (desc[PS5_ZC_FLAGS] != 0 || desc[PS5_ZC_PLANES] != 1) return 9;
    if (ps5_zc_words64(desc + PS5_ZC_MODIFIER) != PS5_ZC_MOD_INVALID) return 10;
    if (desc[PS5_ZC_DEPTH] != 1 || desc[PS5_ZC_MIPS] != 1 ||
        desc[PS5_ZC_LAYERS] != 1 || desc[PS5_ZC_SAMPLES] != VK_SAMPLE_COUNT_1_BIT) return 12;
    if (width > UINT32_MAX / 4 || stride < width * 4 || (stride & 3) || (offset & 3)) return 13;
    if ((uint64_t)offset + (uint64_t)stride * (height - 1) +
        (uint64_t)width * 4 > extent) return 14;
    return 0;
}
static inline int ps5_zc_desc_is_dumb(const uint32_t *desc) {
    return (desc[PS5_ZC_IMAGE_FLAGS] & PS5_ZC_IMAGE_DUMB_WINDOW) != 0;
}
static inline unsigned ps5_zc_desc_check_dumb(const uint32_t *desc, uint32_t width, uint32_t height) {
    const uint64_t window = ps5_zc_words64(desc + PS5_ZC_PHYS);
    const uint64_t extent = ps5_zc_words64(desc + PS5_ZC_EXTENT);
    const uint32_t stride = desc[PS5_ZC_PLANE0_STRIDE];
    if (!window || (window & 0x3fff) || !extent || (extent & 0x3fff) || extent > SIZE_MAX ||
            window > UINTPTR_MAX - extent) return 1;
    if (desc[PS5_ZC_WIDTH] != width || desc[PS5_ZC_HEIGHT] != height) return 2;
    if (desc[PS5_ZC_ALIGNMENT] != 0x4000) return 3;
    if (desc[PS5_ZC_FORMAT] != VK_FORMAT_R8G8B8A8_UNORM &&
            desc[PS5_ZC_FORMAT] != VK_FORMAT_B8G8R8A8_UNORM) return 5;
    if (desc[PS5_ZC_TILING] != VK_IMAGE_TILING_LINEAR) return 6;
    if (!(desc[PS5_ZC_USAGE] & VK_IMAGE_USAGE_SAMPLED_BIT)) return 7;
    if (desc[PS5_ZC_FLAGS] != 0) return 8;
    if (desc[PS5_ZC_PLANES] != 1 || desc[PS5_ZC_PLANE0_OFFSET] != 0) return 9;
    if (ps5_zc_words64(desc + PS5_ZC_MODIFIER) != PS5_ZC_MOD_INVALID) return 10;
    if (desc[PS5_ZC_IMAGE_FLAGS] != PS5_ZC_IMAGE_DUMB_WINDOW) return 11;
    if (desc[PS5_ZC_DEPTH] != 1 || desc[PS5_ZC_MIPS] != 1 || desc[PS5_ZC_LAYERS] != 1 ||
            desc[PS5_ZC_SAMPLES] != VK_SAMPLE_COUNT_1_BIT) return 12;
    if (width > UINT32_MAX / 4 || stride < width * 4 || (stride & 3)) return 13;
    if ((uint64_t)stride * (height - 1) + (uint64_t)width * 4 > extent) return 14;
    return 0;
}
#endif
