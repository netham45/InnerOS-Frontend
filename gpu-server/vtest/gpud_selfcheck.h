/* The renderer self-check (`gpud selfcheck`): does the GPU stack under gpud draw into and read back 10-bit and 8-bit shared textures correctly?
 *
 * Spotify's video overlay frames are R10G10B10A2 textures (virgl format 8, bind 0x14000a: render target | sampler | scanout | shared) at 426x320 and 480x360; the host tests (llvmpipe, Zink on
 * lavapipe) draw into them, upload to them and read them back bit-exact, and only the console's own renderer (vrend -> Zink -> RADV on GC 10.1.3, described to RADV as GFX10.3) could still be
 * wrong.  gpud therefore asks it once per start, as a vtest client of its own socket, with the exact commands a guest sends:
 *   clear: a CLEAR through a surface of the texture, then TRANSFER_GET of the whole texture; every texel must be the clear colour packed for the format;
 *   put:   TRANSFER_PUT of random rows at a padded pitch, then TRANSFER_GET of the same box; every row must come back as it went.
 * for R10G10B10A2 and R8G8B8A8 at 426x320 and 1898x1029: eight cases, one log line each (pass, or the first mismatching texel).
 *
 * Pure helpers: no allocation, no logging, no sockets (tests/vtest-selfcheck.c drives them); the client is in vtest.c. */
#ifndef PS5WL_GPUD_SELFCHECK_H
#define PS5WL_GPUD_SELFCHECK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define GPUD_SC_FMT_RGB10 8u               /* VIRGL_FORMAT_R10G10B10A2_UNORM: R in the low bits */
#define GPUD_SC_FMT_RGBA8 67u              /* VIRGL_FORMAT_R8G8B8A8_UNORM */
#define GPUD_SC_BIND 0x14000au             /* render target | sampler view | scanout | shared: what Spotify's video frames are created with */
#define GPUD_SC_BUDGET_MS 3000u            /* the whole self-check; the rest of it is abandoned with one line */
#define GPUD_SC_MAX_BYTES (1898u * 1029u * 4u + 64u * 1029u)

struct gpud_sc_case {
    const char *what;                      /* "clear" or "put" */
    uint32_t fmt, w, h;
    bool put;
};

#define GPUD_SC_CASES 8u
static const struct gpud_sc_case gpud_sc_cases[GPUD_SC_CASES] = {
    { "clear", GPUD_SC_FMT_RGB10, 426, 320, false },  { "put", GPUD_SC_FMT_RGB10, 426, 320, true },
    { "clear", GPUD_SC_FMT_RGBA8, 426, 320, false },  { "put", GPUD_SC_FMT_RGBA8, 426, 320, true },
    { "clear", GPUD_SC_FMT_RGB10, 1898, 1029, false }, { "put", GPUD_SC_FMT_RGB10, 1898, 1029, true },
    { "clear", GPUD_SC_FMT_RGBA8, 1898, 1029, false }, { "put", GPUD_SC_FMT_RGBA8, 1898, 1029, true },
};

static inline uint32_t gpud_sc_next(uint32_t *s)
{
    uint32_t x = *s ? *s : 0x9e3779b9u;

    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return *s = x;
}

/* The row pitch a GBM-style buffer has: the row padded to 64 bytes. */
static inline uint32_t gpud_sc_pitch(uint32_t w)
{
    return (w * 4u + 63u) & ~63u;
}

/* Bytes of a TRANSFER_PUT / TRANSFER_GET of the whole texture at that pitch: the last row has no padding. */
static inline uint32_t gpud_sc_bytes(uint32_t w, uint32_t h)
{
    return gpud_sc_pitch(w) * (h - 1u) + w * 4u;
}

/* A clear colour with known channels: `colour` as the CLEAR command carries it (float), `texel` as the texture must hold it.  R10G10B10A2: 10-bit R in the low bits, 2-bit A on top;
 * R8G8B8A8: the bytes R G B A.  Channels are chosen so chan / max is exact to the nearest step. */
static inline void gpud_sc_clear_colour(uint32_t fmt, uint32_t *seed, float colour[4], uint32_t *texel)
{
    if (fmt == GPUD_SC_FMT_RGB10) {
        const uint32_t r = gpud_sc_next(seed) % 1024u, g = gpud_sc_next(seed) % 1024u, b = gpud_sc_next(seed) % 1024u, a = gpud_sc_next(seed) % 4u;

        colour[0] = (float)r / 1023.0f, colour[1] = (float)g / 1023.0f, colour[2] = (float)b / 1023.0f, colour[3] = (float)a / 3.0f;
        *texel = r | g << 10 | b << 20 | a << 30;
    } else {
        const uint32_t r = gpud_sc_next(seed) & 255u, g = gpud_sc_next(seed) & 255u, b = gpud_sc_next(seed) & 255u, a = gpud_sc_next(seed) & 255u;

        colour[0] = (float)r / 255.0f, colour[1] = (float)g / 255.0f, colour[2] = (float)b / 255.0f, colour[3] = (float)a / 255.0f;
        *texel = r | g << 8 | b << 16 | a << 24;
    }
}

/* Rows of random texels at `pitch`, the padding 0xEE; `buf` holds gpud_sc_bytes(w, h) bytes. */
static inline void gpud_sc_fill_rows(uint8_t *buf, uint32_t w, uint32_t h, uint32_t pitch, uint32_t *seed)
{
    uint32_t y, x;

    for (y = 0; y < h; y++) {
        uint8_t *row = buf + (size_t)y * pitch;

        for (x = 0; x < w * 4u; x += 4u) {
            const uint32_t v = gpud_sc_next(seed);

            memcpy(row + x, &v, 4);
        }
        if (y + 1u < h)
            memset(row + w * 4u, 0xEE, pitch - w * 4u);
    }
}

struct gpud_sc_mismatch {
    bool bad;
    uint32_t x, y, got, want;              /* the first texel that differs */
    uint64_t count;                        /* texels that differ */
};

static inline uint32_t gpud_sc_texel(const uint8_t *p)
{
    uint32_t v;

    memcpy(&v, p, 4);
    return v;
}

/* `got` against `want`, both w x h texels at `pitch`. */
static inline struct gpud_sc_mismatch gpud_sc_compare_rows(const uint8_t *got, const uint8_t *want, uint32_t w, uint32_t h, uint32_t pitch)
{
    struct gpud_sc_mismatch m;
    uint32_t y, x;

    memset(&m, 0, sizeof(m));
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            const uint32_t g = gpud_sc_texel(got + (size_t)y * pitch + x * 4u), v = gpud_sc_texel(want + (size_t)y * pitch + x * 4u);

            if (g == v)
                continue;
            if (!m.bad)
                m.bad = true, m.x = x, m.y = y, m.got = g, m.want = v;
            m.count++;
        }
    return m;
}

/* `got` against one texel everywhere. */
static inline struct gpud_sc_mismatch gpud_sc_compare_solid(const uint8_t *got, uint32_t texel, uint32_t w, uint32_t h, uint32_t pitch)
{
    struct gpud_sc_mismatch m;
    uint32_t y, x;

    memset(&m, 0, sizeof(m));
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            const uint32_t g = gpud_sc_texel(got + (size_t)y * pitch + x * 4u);

            if (g == texel)
                continue;
            if (!m.bad)
                m.bad = true, m.x = x, m.y = y, m.got = g, m.want = texel;
            m.count++;
        }
    return m;
}

/* The commands of a clear, as a virgl command stream: CREATE_OBJECT SURFACE (handle, resource, format, level 0, layers 0), SET_FRAMEBUFFER_STATE (one colour buffer), CLEAR PIPE_CLEAR_COLOR0,
 * then DESTROY_OBJECT of the surface.  Returns the dwords written (at most GPUD_SC_STREAM_DWORDS). */
#define GPUD_SC_STREAM_DWORDS 24u
static inline uint32_t gpud_sc_clear_stream(uint32_t *out, uint32_t surface, uint32_t resource, uint32_t fmt, const float colour[4], bool destroy)
{
    uint32_t n = 0, i;

    out[n++] = 1u | (8u << 8) | (5u << 16), out[n++] = surface, out[n++] = resource, out[n++] = fmt, out[n++] = 0, out[n++] = 0;
    out[n++] = 5u | (3u << 16), out[n++] = 1, out[n++] = 0, out[n++] = surface;
    out[n++] = 7u | (8u << 16), out[n++] = 0x4u;
    for (i = 0; i < 4; i++)
        memcpy(&out[n++], &colour[i], 4);
    out[n++] = 0, out[n++] = 0, out[n++] = 0;
    if (destroy)
        out[n++] = 3u | (8u << 8) | (1u << 16), out[n++] = surface;
    return n;
}

/* One SUBMIT_CMD2 request body (after the vtest header): one batch, no fence, the command stream `cmd` of `ndw` dwords.  Returns the dwords written. */
static inline uint32_t gpud_sc_submit2(uint32_t *out, const uint32_t *cmd, uint32_t ndw)
{
    uint32_t n = 0;

    out[n++] = 1;                          /* batches */
    out[n++] = 1;                          /* VCMD_SUBMIT_CMD2_FLAG_RING_IDX */
    out[n++] = 9;                          /* command offset (dwords of the request) */
    out[n++] = ndw;
    out[n++] = 9u + ndw;                   /* sync offset */
    out[n++] = 0;                          /* no sync point */
    out[n++] = 0, out[n++] = 0, out[n++] = 0;
    memcpy(&out[n], cmd, (size_t)ndw * 4u);
    return n + ndw;
}

/* TRANSFER_PUT / TRANSFER_GET words: [res, level, stride, layer_stride, x, y, z, w, h, d, bytes]. */
static inline void gpud_sc_transfer_words(uint32_t *out, uint32_t resource, uint32_t w, uint32_t h)
{
    out[0] = resource, out[1] = 0, out[2] = gpud_sc_pitch(w), out[3] = 0, out[4] = 0, out[5] = 0, out[6] = 0, out[7] = w, out[8] = h, out[9] = 1, out[10] = gpud_sc_bytes(w, h);
}

/* The one log line of a case: "gpud selfcheck clear fmt=8 426x320 bind=0x14000a: pass us=1234", or the failure with its first texel (status words are the server's errnos). */
static inline size_t gpud_sc_text(char *out, size_t cap, const struct gpud_sc_case *c, const struct gpud_sc_mismatch *m, int status, const char *why, uint64_t us)
{
    int n;

    if (cap == 0)
        return 0;
    if (why != NULL)
        n = snprintf(out, cap, "gpud selfcheck %s fmt=%u %ux%u bind=%#x: FAIL %s (status=%d) us=%llu", c->what, c->fmt, c->w, c->h, GPUD_SC_BIND, why, status, (unsigned long long)us);
    else if (m->bad)
        n = snprintf(out, cap, "gpud selfcheck %s fmt=%u %ux%u bind=%#x: FAIL first texel x=%u y=%u got=%#010x want=%#010x (%llu of %u differ) us=%llu", c->what, c->fmt, c->w, c->h,
                     GPUD_SC_BIND, m->x, m->y, m->got, m->want, (unsigned long long)m->count, c->w * c->h, (unsigned long long)us);
    else
        n = snprintf(out, cap, "gpud selfcheck %s fmt=%u %ux%u bind=%#x: pass us=%llu", c->what, c->fmt, c->w, c->h, GPUD_SC_BIND, (unsigned long long)us);
    if (n < 0)
        return 0;
    return (size_t)n >= cap ? cap - 1u : (size_t)n;
}

#endif
