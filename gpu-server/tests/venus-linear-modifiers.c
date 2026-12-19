/* SPDX-License-Identifier: MIT */
/* The DRM modifiers the host's Venus answers for a format (the guest's Wayland WSI builds its swapchain from them; an
 * empty list is VK_ERROR_OUT_OF_HOST_MEMORY in Mesa's wsi_configure_native_image, and vkcube, which takes the first
 * format KWin offers, A2R10G10B10, then crashes in vkGetSwapchainImagesKHR).  This runs the code of
 * vkGetPhysicalDeviceFormatProperties2's handler (vkr_linear_modifier_lists, patch 0085) over what the host's own
 * linear tiling answered, both as the guest asks: a count query (no array), then the array.
 *   - a colour format the host can make a linear image of (any of them: 58, 64, 97, 91 and 4 included) reports exactly
 *     one modifier, LINEAR, one plane, with the host's linear tiling features;
 *   - the four 8-bit formats answer as before (the same entry, the same counts);
 *   - a format the host has no linear tiling for, and the formats that have no linear WSI image (undefined,
 *     depth/stencil, block-compressed, multi-planar), report none. */
#include "vkr_linear.h"

#include <assert.h>
#include <stdio.h>

struct query {
    VkFormatProperties2 props;
    VkFormatProperties3 props3;
    VkDrmFormatModifierPropertiesListEXT list;
    VkDrmFormatModifierPropertiesList2EXT list2;
    VkDrmFormatModifierPropertiesEXT entry[2];
    VkDrmFormatModifierProperties2EXT entry2[2];
};

/* The guest's structure chain: FormatProperties2 -> FormatProperties3 -> list -> list2; CAPACITY entries to fill, or
 * none (a count query).  The host's answer is the linear features it gave (zero: no linear tiling). */
static void ask(struct query *q, VkFormat format, uint32_t capacity, VkFormatFeatureFlags linear, VkFormatFeatureFlags2 linear2)
{
    memset(q, 0, sizeof(*q));
    q->props.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
    q->props.pNext = &q->props3;
    q->props3.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3;
    q->props3.pNext = &q->list;
    q->list.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
    q->list.pNext = &q->list2;
    q->list2.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_2_EXT;
    q->list.drmFormatModifierCount = q->list2.drmFormatModifierCount = capacity;
    if (capacity) {
        q->list.pDrmFormatModifierProperties = q->entry;
        q->list2.pDrmFormatModifierProperties = q->entry2;
        /* what the native driver left there is not ours: it must be overwritten or ignored */
        q->entry[0].drmFormatModifier = q->entry2[0].drmFormatModifier = UINT64_C(0x0123456789abcdef);
        q->entry[0].drmFormatModifierPlaneCount = q->entry2[0].drmFormatModifierPlaneCount = 3;
    }
    /* the host's answer (vkGetPhysicalDeviceFormatProperties2 on the native device) */
    q->props.formatProperties.linearTilingFeatures = linear;
    q->props3.linearTilingFeatures = linear2;
    vkr_linear_modifier_lists(format, &q->props, capacity, capacity);
}

static unsigned report(VkFormat format, VkFormatFeatureFlags linear, VkFormatFeatureFlags2 linear2, const char *label)
{
    struct query count, fill;
    ask(&count, format, 0, linear, linear2);
    ask(&fill, format, 1, linear, linear2);
    const unsigned n = count.list.drmFormatModifierCount;
    assert(count.list2.drmFormatModifierCount == n);
    assert(fill.list.drmFormatModifierCount == n && fill.list2.drmFormatModifierCount == n);
    assert(n <= 1);
    if (n) {
        assert(fill.entry[0].drmFormatModifier == VKR_LINEAR_MODIFIER);
        assert(fill.entry[0].drmFormatModifierPlaneCount == 1);
        assert(fill.entry[0].drmFormatModifierTilingFeatures == linear);
        assert(fill.entry2[0].drmFormatModifier == VKR_LINEAR_MODIFIER);
        assert(fill.entry2[0].drmFormatModifierPlaneCount == 1);
        assert(fill.entry2[0].drmFormatModifierTilingFeatures == linear2);
    }
    printf("venus-linear-modifiers: %-34s format=%-10u modifiers=%u\n", label, (unsigned)format, n);
    return n;
}

/* the same handler without VkFormatProperties3 in the chain: the entry carries the VkFormatProperties2 features */
static void test_no_props3(void)
{
    struct query q;
    ask(&q, VK_FORMAT_A2R10G10B10_UNORM_PACK32, 1, 0x1dd83, 0xdead);
    q.props.pNext = &q.list;   /* drop FormatProperties3 */
    q.list.drmFormatModifierCount = q.list2.drmFormatModifierCount = 1;
    vkr_linear_modifier_lists(VK_FORMAT_A2R10G10B10_UNORM_PACK32, &q.props, 1, 1);
    assert(q.list2.drmFormatModifierCount == 1);
    assert(q.entry2[0].drmFormatModifierTilingFeatures == 0x1dd83);
}

/* the guest asks for neither list: nothing to fill, nothing to write */
static void test_no_lists(void)
{
    VkFormatProperties2 props = { .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2 };
    props.formatProperties.linearTilingFeatures = 0x1dd83;
    vkr_linear_modifier_lists(VK_FORMAT_B8G8R8A8_UNORM, &props, 0, 0);
    assert(props.pNext == NULL && props.formatProperties.linearTilingFeatures == 0x1dd83);
}

int main(void)
{
    const VkFormatFeatureFlags f = 0x1dd83;       /* what native RADV gives a renderable linear colour format */
    const VkFormatFeatureFlags2 f2 = 0x1dd83;

    /* the numbers vkcube reported in the guest (vkGetPhysicalDeviceSurfaceFormatsKHR: 58 64 43 37 50 44 97 91 4) */
    assert(VK_FORMAT_A2R10G10B10_UNORM_PACK32 == 58 && VK_FORMAT_A2B10G10R10_UNORM_PACK32 == 64);
    assert(VK_FORMAT_R16G16B16A16_SFLOAT == 97 && VK_FORMAT_R16G16B16A16_UNORM == 91 && VK_FORMAT_R5G6B5_UNORM_PACK16 == 4);

    /* the formats whose lists were empty, so that Mesa's WSI failed the swapchain */
    assert(report(VK_FORMAT_A2R10G10B10_UNORM_PACK32, f, f2, "A2R10G10B10_UNORM_PACK32 (58)") == 1);
    assert(report(VK_FORMAT_A2B10G10R10_UNORM_PACK32, f, f2, "A2B10G10R10_UNORM_PACK32 (64)") == 1);
    assert(report(VK_FORMAT_R16G16B16A16_SFLOAT, f, f2, "R16G16B16A16_SFLOAT (97)") == 1);
    assert(report(VK_FORMAT_R16G16B16A16_UNORM, f, f2, "R16G16B16A16_UNORM (91)") == 1);
    assert(report(VK_FORMAT_R5G6B5_UNORM_PACK16, f, f2, "R5G6B5_UNORM_PACK16 (4)") == 1);

    /* unchanged: the four 8-bit formats */
    assert(report(VK_FORMAT_B8G8R8A8_UNORM, f, f2, "B8G8R8A8_UNORM (44)") == 1);
    assert(report(VK_FORMAT_B8G8R8A8_SRGB, f, f2, "B8G8R8A8_SRGB (50)") == 1);
    assert(report(VK_FORMAT_R8G8B8A8_UNORM, f, f2, "R8G8B8A8_UNORM (37)") == 1);
    assert(report(VK_FORMAT_R8G8B8A8_SRGB, f, f2, "R8G8B8A8_SRGB (43)") == 1);

    /* the host's answer decides: no linear tiling, no modifier, whatever the format */
    assert(report(VK_FORMAT_A2R10G10B10_UNORM_PACK32, 0, 0, "58, host has no linear tiling") == 0);
    assert(report(VK_FORMAT_B8G8R8A8_UNORM, 0, 0, "44, host has no linear tiling") == 0);

    /* formats that have no linear WSI image */
    assert(report(VK_FORMAT_UNDEFINED, f, f2, "UNDEFINED") == 0);
    assert(report(VK_FORMAT_D16_UNORM, f, f2, "D16_UNORM") == 0);
    assert(report(VK_FORMAT_D32_SFLOAT_S8_UINT, f, f2, "D32_SFLOAT_S8_UINT") == 0);
    assert(report(VK_FORMAT_BC1_RGB_UNORM_BLOCK, f, f2, "BC1_RGB_UNORM_BLOCK") == 0);
    assert(report(VK_FORMAT_ASTC_4x4_UNORM_BLOCK, f, f2, "ASTC_4x4_UNORM_BLOCK") == 0);
    assert(report(VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, f, f2, "G8_B8R8_2PLANE_420_UNORM") == 0);
    assert(report(VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM, f, f2, "G8_B8_R8_3PLANE_420_UNORM") == 0);

    /* the single-plane colour formats outside the core range */
    assert(report(VK_FORMAT_A4R4G4B4_UNORM_PACK16, f, f2, "A4R4G4B4_UNORM_PACK16") == 1);
    assert(report(VK_FORMAT_A8_UNORM, f, f2, "A8_UNORM") == 1);

    test_no_props3();
    test_no_lists();
    puts("venus-linear-modifiers: ok");
    return 0;
}
