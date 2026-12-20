/* SPDX-License-Identifier: MIT */
/* The host's linear alias of a guest Venus image (patch 0175, vkr_linear_alias.h): which guest formats it imports, as
 * which Vulkan format, and when Zink's GL texture is the guest's image.  The numbers are the ones measured on the console
 * (Bazzite guest, vkcube on Wayland, set-type commands rejected with errno 45 in the collector log):
 *   - the default swapchain format A2R10G10B10 (58) reaches the host as virgl format 233 (B10G10R10X2), 500x500, stride
 *     2048, in a 1024000 byte allocation: it was refused as an unsupported format (black window);
 *   - 641x483 B8G8R8A8 (stride 2816, slice 1360128) in a 1363968 byte allocation and 300x200 (stride 1280, slice 256000)
 *     in 258048 were refused because the allocation is not exactly the slice (black window);
 *   - 500x500 and 1280x720 (allocation = slice) were imported and drew (vkcube on the guest, KWin screenshot). */
#include "vkr_linear_alias.h"

#include <assert.h>
#include <stdio.h>

/* Zink's answer for the texture of an image of this geometry in an allocation of MAP bytes (ALLOC rounded to 4 KiB) */
static const char *check(uint32_t w, uint32_t h, uint64_t stride, uint64_t map, uint64_t proof_size)
{
    return vkr_alias_layout(w, h, stride, 0, map, 0, stride, proof_size, 0);
}

static void formats(void)
{
    /* the console's default: A2R10G10B10 as KWin's EGL import names it */
    const struct vkr_alias_format *f = vkr_alias_format(VIRGL_FORMAT_B10G10R10X2_UNORM);
    assert(f && f->virgl == 233 && f->vk == VK_FORMAT_A2R10G10B10_UNORM_PACK32 && f->alpha_one);
    assert(f->vk == 58 && f->vk_swapped == VK_FORMAT_A2B10G10R10_UNORM_PACK32 && f->vk_swapped == 64);
    assert(f->gl_internal == 0x8059u);

    const uint32_t imported[] = {
        VIRGL_FORMAT_B8G8R8A8_UNORM, VIRGL_FORMAT_B8G8R8X8_UNORM, VIRGL_FORMAT_R8G8B8A8_UNORM, VIRGL_FORMAT_R8G8B8X8_UNORM,
        VIRGL_FORMAT_B10G10R10A2_UNORM, VIRGL_FORMAT_B10G10R10X2_UNORM, VIRGL_FORMAT_R10G10B10A2_UNORM, VIRGL_FORMAT_R10G10B10X2_UNORM,
    };
    for (unsigned i = 0; i < sizeof(imported) / sizeof(imported[0]); i++) {
        f = vkr_alias_format(imported[i]);
        assert(f && f->virgl == imported[i] && f->vk != VK_FORMAT_UNDEFINED);
        assert(f->alpha_one == (imported[i] == VIRGL_FORMAT_B8G8R8X8_UNORM || imported[i] == VIRGL_FORMAT_R8G8B8X8_UNORM ||
                                imported[i] == VIRGL_FORMAT_B10G10R10X2_UNORM || imported[i] == VIRGL_FORMAT_R10G10B10X2_UNORM));
    }
    /* 8-bit: GL_BGRA8_EXT / GL_RGBA8 name the bytes exactly: no exchange is ever accepted */
    assert(vkr_alias_format(VIRGL_FORMAT_B8G8R8A8_UNORM)->gl_internal == 0x93A1u);
    assert(vkr_alias_format(VIRGL_FORMAT_R8G8B8A8_UNORM)->gl_internal == 0x8058u);
    assert(vkr_alias_format(VIRGL_FORMAT_B8G8R8A8_UNORM)->vk == VK_FORMAT_B8G8R8A8_UNORM);
    assert(vkr_alias_format(VIRGL_FORMAT_B8G8R8A8_UNORM)->vk_swapped == VK_FORMAT_UNDEFINED);
    assert(vkr_alias_format(VIRGL_FORMAT_R8G8B8A8_UNORM)->vk == VK_FORMAT_R8G8B8A8_UNORM);

    /* not imported: 16-bit and 64-bit, sRGB names, 24-bit, depth, nothing */
    assert(!vkr_alias_format(VIRGL_FORMAT_B5G6R5_UNORM));
    assert(!vkr_alias_format(VIRGL_FORMAT_R16G16B16A16_FLOAT));
    assert(!vkr_alias_format(VIRGL_FORMAT_R16G16B16A16_UNORM));
    assert(!vkr_alias_format(VIRGL_FORMAT_B8G8R8A8_SRGB));
    assert(!vkr_alias_format(VIRGL_FORMAT_R8G8B8_UNORM));
    assert(!vkr_alias_format(VIRGL_FORMAT_Z32_FLOAT));
    assert(!vkr_alias_format(VIRGL_FORMAT_NONE));
    printf("venus-linear-alias: formats ok\n");
}

static void proof_format(void)
{
    bool swap;
    /* guest A2R10G10B10: Zink's GL_RGB10_A2 is A2B10G10R10 -> accepted with red and blue exchanged */
    const struct vkr_alias_format *f = vkr_alias_format(VIRGL_FORMAT_B10G10R10X2_UNORM);
    assert(vkr_alias_proof_format(f, VK_FORMAT_A2B10G10R10_UNORM_PACK32, &swap) && swap);
    /* ... and if Zink chose the matching order, no exchange */
    assert(vkr_alias_proof_format(f, VK_FORMAT_A2R10G10B10_UNORM_PACK32, &swap) && !swap);
    /* guest A2B10G10R10: the mirror image */
    f = vkr_alias_format(VIRGL_FORMAT_R10G10B10A2_UNORM);
    assert(vkr_alias_proof_format(f, VK_FORMAT_A2B10G10R10_UNORM_PACK32, &swap) && !swap);
    assert(vkr_alias_proof_format(f, VK_FORMAT_A2R10G10B10_UNORM_PACK32, &swap) && swap);
    /* another format is some other image */
    assert(!vkr_alias_proof_format(f, VK_FORMAT_B8G8R8A8_UNORM, &swap) && !swap);
    assert(!vkr_alias_proof_format(f, VK_FORMAT_R16G16B16A16_UNORM, &swap));
    assert(!vkr_alias_proof_format(f, VK_FORMAT_UNDEFINED, &swap));
    /* 8-bit: only the exact format, never an exchange (the bytes would be read with red and blue swapped) */
    f = vkr_alias_format(VIRGL_FORMAT_B8G8R8A8_UNORM);
    assert(vkr_alias_proof_format(f, VK_FORMAT_B8G8R8A8_UNORM, &swap) && !swap);
    assert(!vkr_alias_proof_format(f, VK_FORMAT_R8G8B8A8_UNORM, &swap) && !swap);
    f = vkr_alias_format(VIRGL_FORMAT_R8G8B8X8_UNORM);
    assert(vkr_alias_proof_format(f, VK_FORMAT_R8G8B8A8_UNORM, &swap) && !swap);
    assert(!vkr_alias_proof_format(f, VK_FORMAT_B8G8R8A8_UNORM, &swap));
    printf("venus-linear-alias: proof format ok\n");
}

static void layout(void)
{
    /* allocation == slice: what worked before, unchanged */
    assert(!check(500, 500, 2048, 1024000, 1024000));        /* the vkcube default */
    assert(!check(1280, 720, 5120, 3686400, 3686400));
    assert(!check(3840, 2160, 15360, 33177600, 33177600));

    /* the rounded allocations the console refused */
    assert(!check(641, 483, 2816, 1363968, 1360128));         /* Zink reports the slice */
    assert(!check(641, 483, 2816, 1363968, 1363968));         /* or the slice rounded up like the allocation */
    assert(!check(300, 200, 1280, 258048, 256000));
    assert(!check(300, 200, 1280, 258048, 258048));
    assert(!check(1, 1, 256, 4096, 256));                     /* the smallest */

    /* still refused */
    assert(check(641, 483, 2816, 1363968, 1360127));          /* Zink's slice is smaller than the guest's */
    assert(check(641, 483, 2816, 1363968, 1363969));          /* ... or bigger than the allocation */
    assert(check(500, 500, 2048, 1024000 - 4096, 1024000 - 4096)); /* the image does not fit its allocation */
    assert(check(500, 500, 2048, 1024000 + 65536, 1024000));  /* more behind the slice than rounding: aux/metadata */
    assert(!check(500, 500, 2048, 1024000 + 65535, 1024000)); /* just under: rounding */
    assert(!vkr_alias_layout(500, 500, 2048, 0, 1024000, 0, 2048, 1024000, 0));
    assert(vkr_alias_layout(500, 500, 2048, 0, 1024000, 0, 2052, 1024000, 0));   /* another row pitch */
    assert(vkr_alias_layout(500, 500, 2048, 0, 1024000, 256, 2048, 1024000, 0)); /* another offset in the texture */
    assert(vkr_alias_layout(500, 500, 2048, 0, 1024000, 0, 2048, 1024000, 4096)); /* texture inside the allocation */
    assert(vkr_alias_layout(500, 500, 2048, 256, 1024000, 256, 2048, 1024000, 0)); /* the guest's image is not at 0 */
    assert(vkr_alias_layout(500, 500, 1999, 0, 1024000, 0, 1999, 1024000, 0));   /* pitch below the row, or not a pixel multiple */
    assert(vkr_alias_layout(500, 500, 1998 + 3, 0, 1024000, 0, 2001, 1024000, 0));
    assert(vkr_alias_layout(0, 500, 2048, 0, 1024000, 0, 2048, 1024000, 0));
    assert(vkr_alias_layout(500, 0, 2048, 0, 1024000, 0, 2048, 1024000, 0));
    assert(vkr_alias_layout(500, 500, 2048, 0, 0, 0, 2048, 0, 0));
    /* huge strides do not wrap */
    const uint64_t huge = (UINT64_MAX / 8) & ~UINT64_C(3);
    assert(vkr_alias_layout(8192, 8192, huge, 0, UINT64_MAX, 0, huge, UINT64_MAX, 0));
    assert(vkr_alias_layout(8192, 4, huge, 0, huge * 3, 0, huge, huge * 3, 0));      /* 4 rows of it do not fit 3 */
    printf("venus-linear-alias: layout ok\n");
}

int main(void)
{
    formats();
    proof_format();
    layout();
    return 0;
}
