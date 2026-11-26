#ifndef PS5WL_ZC_DESC_H
#define PS5WL_ZC_DESC_H
/* The 23-word scanout image descriptor (lkl_core_abi.h, struct lkl_gpu_image) the GPU host builds and the checks the compositor applies before it samples the window it names: the host fills it
 * (ps5_zc_desc_fill), the core forwards it unchanged in ps5_zc_scanout.create_image, zc_scanout.c checks it (ps5_zc_desc_check) and only then imports the window as a host-memory image.
 * Pure: shared by gpu_host.c, zc_scanout.c and the host test. */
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
/* image flags (word 22): exactly one of NATIVE / LINEAR_WINDOW, plus optionally Y_FLIP */
#define PS5_ZC_IMAGE_NATIVE 1u          /* the driver's native layout of a 3D image: optimal tiling, aliasable */
#define PS5_ZC_IMAGE_DUMB_WINDOW 2u     /* a LINEAR window over pixels the guest / a blob holds, row pitch = plane 0 stride */
#define PS5_ZC_IMAGE_Y_FLIP 4u          /* the rows are stored bottom-up: the compositor flips when it samples */

static inline uint64_t ps5_zc_words64(const uint32_t *words) {
    return (uint64_t)words[0] | ((uint64_t)words[1] << 32);
}

static inline int ps5_zc_desc_is_dumb(const uint32_t *desc) {
    return (desc[PS5_ZC_IMAGE_FLAGS] & PS5_ZC_IMAGE_DUMB_WINDOW) != 0;
}

/* The host's side: a LINEAR (flags 2) or NATIVE (flags 1) window.  `window` is the 16 KiB-aligned address already mapped in this process with the GPU granted. */
static inline void ps5_zc_desc_fill(uint32_t d[PS5_ZC_DESC_WORDS], const void *window, uint64_t window_bytes,
        uint32_t width, uint32_t height, uint32_t stride, uint32_t vk_format, uint32_t image_flags) {
    for (unsigned i = 0; i < PS5_ZC_DESC_WORDS; i++) d[i] = 0;
    const uint64_t at = (uint64_t)(uintptr_t)window;
    d[PS5_ZC_PHYS] = (uint32_t)at; d[PS5_ZC_PHYS + 1] = (uint32_t)(at >> 32);
    d[PS5_ZC_EXTENT] = (uint32_t)window_bytes; d[PS5_ZC_EXTENT + 1] = (uint32_t)(window_bytes >> 32);
    d[PS5_ZC_ALIGNMENT] = 0x4000;
    d[PS5_ZC_WIDTH] = width; d[PS5_ZC_HEIGHT] = height;
    d[PS5_ZC_DEPTH] = d[PS5_ZC_MIPS] = d[PS5_ZC_LAYERS] = 1; d[PS5_ZC_SAMPLES] = VK_SAMPLE_COUNT_1_BIT;
    d[PS5_ZC_FORMAT] = vk_format;
    d[PS5_ZC_USAGE] = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    d[PS5_ZC_FLAGS] = (image_flags & PS5_ZC_IMAGE_NATIVE) ? VK_IMAGE_CREATE_ALIAS_BIT : 0;
    d[PS5_ZC_TILING] = (image_flags & PS5_ZC_IMAGE_NATIVE) ? VK_IMAGE_TILING_OPTIMAL : VK_IMAGE_TILING_LINEAR;
    d[PS5_ZC_MODIFIER] = (uint32_t)PS5_ZC_MOD_INVALID; d[PS5_ZC_MODIFIER + 1] = (uint32_t)(PS5_ZC_MOD_INVALID >> 32);
    d[PS5_ZC_PLANES] = 1;
    d[PS5_ZC_PLANE0_STRIDE] = stride;
    d[PS5_ZC_IMAGE_FLAGS] = image_flags;
}

/* 0 when the descriptor names a sampled single-plane RGBA8 / BGRA8 image of exactly width x height in a 16 KiB-granular window of this process, linear (a dumb / blob window: the row pitch is the
 * stride) or in the driver's native optimal layout (aliasable); otherwise a reason (1-based, for logs).  The address itself is only trusted after gpu_image.c's table confirms the host made it. */
static inline unsigned ps5_zc_desc_check(const uint32_t *desc, uint32_t width, uint32_t height) {
    const uint64_t window = ps5_zc_words64(desc + PS5_ZC_PHYS);
    const uint64_t extent = ps5_zc_words64(desc + PS5_ZC_EXTENT);
    const uint32_t stride = desc[PS5_ZC_PLANE0_STRIDE];
    const uint32_t flags = desc[PS5_ZC_IMAGE_FLAGS];
    if (!window || (window & 0x3fff) || !extent || (extent & 0x3fff) || extent > SIZE_MAX ||
            window > UINTPTR_MAX - extent) return 1;
    if (desc[PS5_ZC_WIDTH] != width || desc[PS5_ZC_HEIGHT] != height) return 2;
    if (desc[PS5_ZC_ALIGNMENT] != 0x4000) return 3;
    if (desc[PS5_ZC_FORMAT] != VK_FORMAT_R8G8B8A8_UNORM &&
            desc[PS5_ZC_FORMAT] != VK_FORMAT_B8G8R8A8_UNORM) return 5;
    if (!(desc[PS5_ZC_USAGE] & VK_IMAGE_USAGE_SAMPLED_BIT)) return 7;
    if (desc[PS5_ZC_PLANES] != 1 || desc[PS5_ZC_PLANE0_OFFSET] != 0) return 9;
    if (ps5_zc_words64(desc + PS5_ZC_MODIFIER) != PS5_ZC_MOD_INVALID) return 10;
    if ((flags & ~(PS5_ZC_IMAGE_NATIVE | PS5_ZC_IMAGE_DUMB_WINDOW | PS5_ZC_IMAGE_Y_FLIP)) ||
            ((flags & PS5_ZC_IMAGE_NATIVE) != 0) == ((flags & PS5_ZC_IMAGE_DUMB_WINDOW) != 0)) return 11;
    if (desc[PS5_ZC_DEPTH] != 1 || desc[PS5_ZC_MIPS] != 1 || desc[PS5_ZC_LAYERS] != 1 ||
            desc[PS5_ZC_SAMPLES] != VK_SAMPLE_COUNT_1_BIT) return 12;
    if (flags & PS5_ZC_IMAGE_DUMB_WINDOW) {
        if (desc[PS5_ZC_TILING] != VK_IMAGE_TILING_LINEAR) return 6;
        if (desc[PS5_ZC_FLAGS] != 0) return 8;
        if (width > UINT32_MAX / 4 || stride < width * 4 || (stride & 3)) return 13;
        if ((uint64_t)stride * (height - 1) + (uint64_t)width * 4 > extent) return 14;
    } else {
        if (desc[PS5_ZC_TILING] != VK_IMAGE_TILING_OPTIMAL) return 6;
        if (!(desc[PS5_ZC_FLAGS] & VK_IMAGE_CREATE_ALIAS_BIT)) return 8;
    }
    return 0;
}
#endif
