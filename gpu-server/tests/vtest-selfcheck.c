/* Unit test of vtest/gpud_selfcheck.h: the cases, the colours and rows it asks the renderer for, the words it sends and how it judges the answer.
 * cc -std=gnu11 -Wall -Wextra -Werror -Igpu-server/vtest -o build/gpud/vtest-selfcheck gpu-server/tests/vtest-selfcheck.c && build/gpud/vtest-selfcheck
 * Mutation: change a pitch or a byte count, drop the clear stream's surface handle, swap the R and B shifts of the 10-bit texel, count a mismatch once, or stop at the first row, and the asserts fire. */
#include "gpud_selfcheck.h"
#include <assert.h>
#include <stdlib.h>

static void geometry(void)
{
    assert(gpud_sc_pitch(426) == 1728 && gpud_sc_pitch(1898) == 7616 && gpud_sc_pitch(16) == 64 && gpud_sc_pitch(17) == 128);
    assert(gpud_sc_bytes(426, 320) == 1728u * 319u + 1704u);
    assert(gpud_sc_bytes(1898, 1029) == 7616u * 1028u + 7592u);
    assert(gpud_sc_bytes(1898, 1029) <= GPUD_SC_MAX_BYTES);
    assert(GPUD_SC_CASES == 8 && gpud_sc_cases[0].fmt == GPUD_SC_FMT_RGB10 && !gpud_sc_cases[0].put && gpud_sc_cases[1].put && gpud_sc_cases[2].fmt == GPUD_SC_FMT_RGBA8);
    assert(gpud_sc_cases[4].w == 1898 && gpud_sc_cases[4].h == 1029 && gpud_sc_cases[0].w == 426 && gpud_sc_cases[0].h == 320);
    assert(GPUD_SC_BIND == (0x100000u | 0x40000u | 0xau));
}

static void colours(void)
{
    uint32_t seed = 5, texel, i;
    float c[4];

    for (i = 0; i < 200; i++) {
        gpud_sc_clear_colour(GPUD_SC_FMT_RGB10, &seed, c, &texel);
        assert((uint32_t)(c[0] * 1023.0f + 0.5f) == (texel & 1023u) && (uint32_t)(c[1] * 1023.0f + 0.5f) == (texel >> 10 & 1023u));
        assert((uint32_t)(c[2] * 1023.0f + 0.5f) == (texel >> 20 & 1023u) && (uint32_t)(c[3] * 3.0f + 0.5f) == (texel >> 30));
        gpud_sc_clear_colour(GPUD_SC_FMT_RGBA8, &seed, c, &texel);
        assert((uint32_t)(c[0] * 255.0f + 0.5f) == (texel & 255u) && (uint32_t)(c[1] * 255.0f + 0.5f) == (texel >> 8 & 255u));
        assert((uint32_t)(c[2] * 255.0f + 0.5f) == (texel >> 16 & 255u) && (uint32_t)(c[3] * 255.0f + 0.5f) == (texel >> 24));
    }
    {   /* the channels differ from each other and between colours: a swapped channel or a reused colour is seen */
        uint32_t a, b;

        seed = 9;
        gpud_sc_clear_colour(GPUD_SC_FMT_RGB10, &seed, c, &a);
        gpud_sc_clear_colour(GPUD_SC_FMT_RGB10, &seed, c, &b);
        assert(a != b && (a & 1023u) != (a >> 20 & 1023u));
    }
}

static void rows(void)
{
    const uint32_t w = 426, h = 4, pitch = gpud_sc_pitch(w), bytes = gpud_sc_bytes(w, h);
    uint8_t *a = malloc(bytes), *b = malloc(bytes);
    uint32_t seed = 3, y, x;
    struct gpud_sc_mismatch m;

    gpud_sc_fill_rows(a, w, h, pitch, &seed);
    for (y = 0; y + 1u < h; y++)
        for (x = w * 4u; x < pitch; x++)
            assert(a[y * pitch + x] == 0xEE);
    memcpy(b, a, bytes);
    m = gpud_sc_compare_rows(b, a, w, h, pitch);
    assert(!m.bad && m.count == 0);
    /* the padding is not compared; a texel is, in its first and its last byte, and every one is counted */
    memset(b + w * 4u, 0x11, pitch - w * 4u);
    assert(!gpud_sc_compare_rows(b, a, w, h, pitch).bad);
    b[2u * pitch + 7u * 4u + 3u] ^= 0x40;
    b[3u * pitch + w * 4u - 1u] ^= 1;
    b[3u * pitch] ^= 0x80;
    m = gpud_sc_compare_rows(b, a, w, h, pitch);
    assert(m.bad && m.x == 7 && m.y == 2 && m.count == 3 && m.got == (gpud_sc_texel(a + 2u * pitch + 28u) ^ 0x40000000u) && m.want == gpud_sc_texel(a + 2u * pitch + 28u));
    /* solid */
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++)
            memcpy(b + y * pitch + x * 4u, &(uint32_t){ 0xa0b0c0d0u }, 4);
    assert(!gpud_sc_compare_solid(b, 0xa0b0c0d0u, w, h, pitch).bad);
    b[1u * pitch + 3u * 4u] ^= 2;
    m = gpud_sc_compare_solid(b, 0xa0b0c0d0u, w, h, pitch);
    assert(m.bad && m.x == 3 && m.y == 1 && m.got == 0xa0b0c0d2u && m.want == 0xa0b0c0d0u && m.count == 1);
    free(a);
    free(b);
}

static void words(void)
{
    uint32_t stream[GPUD_SC_STREAM_DWORDS], req[9 + GPUD_SC_STREAM_DWORDS], x[11], n, i;
    const float colour[4] = { 0.25f, 0.5f, 0.75f, 1.0f };

    n = gpud_sc_clear_stream(stream, 0x7ff00001u, 77, 8, colour, true);
    assert(n == 21 && n <= GPUD_SC_STREAM_DWORDS);
    assert(stream[0] == (1u | 8u << 8 | 5u << 16) && stream[1] == 0x7ff00001u && stream[2] == 77 && stream[3] == 8 && stream[4] == 0 && stream[5] == 0);
    assert(stream[6] == (5u | 3u << 16) && stream[7] == 1 && stream[8] == 0 && stream[9] == 0x7ff00001u);
    assert(stream[10] == (7u | 8u << 16) && stream[11] == 4);
    for (i = 0; i < 4; i++) {
        float f;

        memcpy(&f, &stream[12 + i], 4);
        assert(f == colour[i]);
    }
    assert(stream[16] == 0 && stream[17] == 0 && stream[18] == 0 && stream[19] == (3u | 8u << 8 | 1u << 16) && stream[20] == 0x7ff00001u);
    assert(gpud_sc_clear_stream(stream, 1, 2, 8, colour, false) == 19);
    n = gpud_sc_submit2(req, stream, 19);
    assert(n == 9 + 19 && req[0] == 1 && req[1] == 1 && req[2] == 9 && req[3] == 19 && req[4] == 28 && req[5] == 0 && req[6] == 0 && req[7] == 0 && req[8] == 0 && !memcmp(req + 9, stream, 19 * 4));
    gpud_sc_transfer_words(x, 99, 426, 320);
    assert(x[0] == 99 && x[1] == 0 && x[2] == 1728 && x[3] == 0 && x[4] == 0 && x[5] == 0 && x[6] == 0 && x[7] == 426 && x[8] == 320 && x[9] == 1 && x[10] == 1728u * 319u + 1704u);
}

static void text(void)
{
    char line[300];
    struct gpud_sc_mismatch ok = {0}, bad = { true, 5, 6, 0x11, 0x22, 9 };

    gpud_sc_text(line, sizeof(line), &gpud_sc_cases[0], &ok, 0, NULL, 1234);
    assert(!strcmp(line, "gpud selfcheck clear fmt=8 426x320 bind=0x14000a: pass us=1234"));
    gpud_sc_text(line, sizeof(line), &gpud_sc_cases[5], &bad, 0, NULL, 99);
    assert(!strcmp(line, "gpud selfcheck put fmt=8 1898x1029 bind=0x14000a: FAIL first texel x=5 y=6 got=0x00000011 want=0x00000022 (9 of 1953042 differ) us=99"));
    gpud_sc_text(line, sizeof(line), &gpud_sc_cases[2], &ok, 22, "GET refused", 5);
    assert(!strcmp(line, "gpud selfcheck clear fmt=67 426x320 bind=0x14000a: FAIL GET refused (status=22) us=5"));
    assert(gpud_sc_text(line, 1, &gpud_sc_cases[0], &ok, 0, NULL, 0) == 0 && line[0] == '\0');
}

int main(void)
{
    geometry();
    colours();
    rows();
    words();
    text();
    return 0;
}
