/* SCANOUT_DUMB_BEGIN (0x10E) / SCANOUT_DUMB_RUNS (0x10F) request shapes and the
 * run-set rules, shared by gpud and its host test. Core wire
 * (docs/PS5_ZERO_COPY_PRESENT.md):
 *   BEGIN [width, height, stride bytes, virtio format, total runs] -> [errno, handle lo, hi]
 *   RUNS  [handle lo, hi, START index, n] + n * (frame offset lo, hi, length) -> [errno]
 *         (the chunk that completes `total` answers [errno, N, w0..wN-1])
 * Note the RUNS request carries START only (the total was fixed by BEGIN),
 * unlike ATTACH_RUNS which carries [id, TOTAL, START, n]. */
#ifndef PS5WL_GPUD_PS5_DUMB_SCANOUT_WIRE_H
#define PS5WL_GPUD_PS5_DUMB_SCANOUT_WIRE_H

#include <stdbool.h>
#include <stdint.h>

#define PS5WL_DUMB_GROUP 0x4000u              /* RAMMAP/GPU page: every run starts on one */
#define PS5WL_DUMB_MAX_DIM 16384u
#define PS5WL_DUMB_MAX_RUNS 4096u
#define PS5WL_DUMB_CHUNK_MAX 128u

struct ps5wl_dumb_begin {
    uint32_t width, height, stride, format, total;
};

/* virtio_gpu_formats the 4-byte-per-pixel scanouts use; the Vulkan view of
 * each is B8G8R8A8 or R8G8B8A8 (vrend stores them the same way, X variants
 * are shown opaque). Returns the format class: 1 = BGRA byte order, 2 = RGBA,
 * 0 = unsupported. */
static inline unsigned ps5wl_dumb_format_class(uint32_t virtio_format, bool *opaque)
{
    switch (virtio_format) {
    case 1: *opaque = false; return 1;   /* B8G8R8A8_UNORM */
    case 2: *opaque = true; return 1;    /* B8G8R8X8_UNORM */
    case 67: *opaque = false; return 2;  /* R8G8B8A8_UNORM */
    case 68: *opaque = true; return 2;   /* X8B8G8R8_UNORM... virtio 68 */
    default: return 0;
    }
}

static inline bool ps5wl_dumb_begin_decode(const uint32_t *p, unsigned words, struct ps5wl_dumb_begin *out)
{
    bool opaque;
    if (words != 5) return false;
    struct ps5wl_dumb_begin b = {p[0], p[1], p[2], p[3], p[4]};
    if (!b.width || !b.height || b.width > PS5WL_DUMB_MAX_DIM || b.height > PS5WL_DUMB_MAX_DIM ||
        !ps5wl_dumb_format_class(b.format, &opaque) ||
        b.stride < b.width * 4u || (b.stride & 3u) || !b.total || b.total > PS5WL_DUMB_MAX_RUNS)
        return false;
    *out = b;
    return true;
}

struct ps5wl_dumb_runs_req {
    uint64_t handle;
    uint32_t start, count;
    const uint32_t *runs; /* count * 3 words */
};

static inline bool ps5wl_dumb_runs_decode(const uint32_t *p, unsigned words, struct ps5wl_dumb_runs_req *out)
{
    if (words < 7 || (words - 4u) % 3u) return false;
    uint32_t count = p[3];
    if (!count || count > PS5WL_DUMB_CHUNK_MAX || words != 4u + count * 3u) return false;
    *out = (struct ps5wl_dumb_runs_req){.handle = p[0] | ((uint64_t)p[1] << 32),
                                        .start = p[2], .count = count, .runs = p + 4};
    return out->handle != 0;
}

/* The whole run set, in order, must be showable WITHOUT a copy: every run on a
 * 16 KiB group, every length but the last a whole number of groups (so the
 * runs tile one contiguous address range), inside guest RAM, and enough bytes
 * for the last pixel row. Returns 0 or a positive errno. */
static inline uint32_t ps5wl_dumb_runs_check(const struct ps5wl_dumb_begin *b,
                                             const uint64_t *offset, const uint32_t *length,
                                             unsigned n, uint64_t guest_bytes, uint64_t *total_bytes)
{
    uint64_t total = 0;
    for (unsigned i = 0; i < n; i++) {
        if (!length[i] || (offset[i] & (PS5WL_DUMB_GROUP - 1)) ||
            (i + 1 < n && (length[i] & (PS5WL_DUMB_GROUP - 1))) ||
            offset[i] > guest_bytes || length[i] > guest_bytes - offset[i])
            return 22; /* EINVAL */
        total += length[i];
    }
    const uint64_t need = (uint64_t)b->stride * (b->height - 1) + (uint64_t)b->width * 4u;
    if (total < need) return 22;
    *total_bytes = total;
    return 0;
}

/* The 23-word presenter descriptor of a dumb window (the words the compositor's
 * ps5_zc_desc_check_dumb accepts): a LINEAR, sampled, single-plane image whose
 * memory is already mapped at `base` (gpud's window over the guest pages), not
 * a physical allocation. `cls` is ps5wl_dumb_format_class's result. */
#define PS5WL_VK_FORMAT_R8G8B8A8_UNORM 37u
#define PS5WL_VK_FORMAT_B8G8R8A8_UNORM 44u
#define PS5WL_VK_USAGE_TRANSFER_SRC 0x1u
#define PS5WL_VK_USAGE_SAMPLED 0x4u
#define PS5WL_VK_TILING_LINEAR 1u
#define PS5WL_ZC_IMAGE_DUMB_WINDOW 2u /* image-flags bit 1 (bit 0 = 3D native layout stays clear) */
static inline void ps5wl_dumb_desc_fill(uint32_t d[23], uint64_t base, uint64_t window_bytes,
                                        uint32_t width, uint32_t height, uint32_t stride, unsigned cls)
{
    for (unsigned i = 0; i < 23; i++) d[i] = 0;
    d[0] = (uint32_t)base; d[1] = (uint32_t)(base >> 32);
    d[2] = (uint32_t)window_bytes; d[3] = (uint32_t)(window_bytes >> 32);
    d[4] = PS5WL_DUMB_GROUP;
    d[5] = width; d[6] = height; d[7] = d[8] = d[9] = d[10] = 1;
    d[11] = cls == 1 ? PS5WL_VK_FORMAT_B8G8R8A8_UNORM : PS5WL_VK_FORMAT_R8G8B8A8_UNORM;
    d[12] = PS5WL_VK_USAGE_SAMPLED | PS5WL_VK_USAGE_TRANSFER_SRC;
    d[13] = 0;
    d[14] = PS5WL_VK_TILING_LINEAR;
    d[15] = 0xffffffffu; d[16] = 0x00ffffffu;  /* DRM_FORMAT_MOD_INVALID */
    d[17] = 1; d[18] = stride; d[19] = 0;
    d[22] = PS5WL_ZC_IMAGE_DUMB_WINDOW;
}
#endif
