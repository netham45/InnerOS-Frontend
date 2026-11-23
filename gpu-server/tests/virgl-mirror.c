/* Exactness of the vectorised persistent-buffer reconciliation (vtest/virgl_mirror.h) against the scalar reference that shipped
 * before it, over random sizes, alignments and change patterns in both directions; with a throughput comparison.
 * cc -O2 -std=c11 -Wall -Wextra -Werror -Igpu-server/vtest gpu-server/tests/virgl-mirror.c -o build/virgl-mirror && build/virgl-mirror [bench] */
#define _POSIX_C_SOURCE 200809L
#include "../vtest/virgl_mirror.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

/* the implementation before vectorisation, verbatim semantics */
static uint64_t reference_merge(const uint8_t *src, uint8_t *dst, uint8_t *shadow, size_t size, int to_gpu)
{
    uint64_t copied = 0;
    size_t i = 0;
    for (; i + sizeof(uint64_t) <= size; i += sizeof(uint64_t)) {
        uint64_t old_word, new_word;
        memcpy(&old_word, shadow + i, sizeof(old_word));
        memcpy(&new_word, src + i, sizeof(new_word));
        if (old_word == new_word) continue;
        for (size_t j = i; j < i + sizeof(uint64_t); j++) {
            if (src[j] == shadow[j]) continue;
            if (to_gpu || dst[j] == shadow[j]) { dst[j] = src[j]; copied++; }
            shadow[j] = src[j];
        }
    }
    for (; i < size; i++) {
        if (src[i] == shadow[i]) continue;
        if (to_gpu || dst[i] == shadow[i]) { dst[i] = src[i]; copied++; }
        shadow[i] = src[i];
    }
    return copied;
}

static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (uint32_t)(rng >> 16); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec * 1e-9; }

int main(int argc, char **argv)
{
    (void)argv;
    /* equality primitive at every size and every differing position near block/vector boundaries */
    for (size_t n = 0; n <= 300; n++) {
        uint8_t a[304], b[304];
        for (size_t i = 0; i < sizeof(a); i++) a[i] = b[i] = (uint8_t)rnd();
        assert(ps5wl_mirror_equal(a, b, n));
        for (size_t at = 0; at < n; at++) {
            b[at] ^= 0x40;
            assert(!ps5wl_mirror_equal(a, b, n));
            b[at] ^= 0x40;
        }
    }
#if defined(__x86_64__)
    for (size_t n = 0; n <= 1100; n += 7) {          /* both vector paths agree with memcmp, unaligned starts */
        uint8_t *a = malloc(n + 64), *b = malloc(n + 64);
        for (size_t off = 0; off < 3; off++) {
            for (size_t i = 0; i < n + 64; i++) a[i] = b[i] = (uint8_t)rnd();
            assert(ps5wl_mirror_equal_sse2(a + off, b + off, n));
            if (ps5wl_mirror_have_avx2()) assert(ps5wl_mirror_equal_avx2(a + off, b + off, n));
            if (n) {
                size_t at = rnd() % n;
                b[off + at] ^= 1;
                assert(!ps5wl_mirror_equal_sse2(a + off, b + off, n));
                if (ps5wl_mirror_have_avx2()) assert(!ps5wl_mirror_equal_avx2(a + off, b + off, n));
            }
        }
        free(a); free(b);
    }
#endif
    /* merge against the reference: random sizes, then many rounds of sparse / dense / conflicting writes, both directions */
    for (unsigned round = 0; round < 400; round++) {
        size_t size = 1 + rnd() % 9000;
        uint8_t *g1 = malloc(size), *g2 = malloc(size), *s1 = malloc(size), *s2 = malloc(size), *h1 = malloc(size), *h2 = malloc(size);
        for (size_t i = 0; i < size; i++) g1[i] = g2[i] = s1[i] = s2[i] = h1[i] = h2[i] = 0;   /* gpu, shm(guest), shadow start zeroed */
        for (unsigned step = 0; step < 24; step++) {
            const int to_gpu = rnd() & 1;
            const unsigned density = 1u << (rnd() % 12);                            /* dirty bytes per ~density */
            const unsigned side = rnd() % 3;                                         /* guest writes, gpu writes, both */
            for (size_t i = 0; i < size; i += 1 + rnd() % density) {
                uint8_t v = (uint8_t)rnd();
                if (side != 1) { s1[i] = s2[i] = v; }
                if (side != 0) { uint8_t w = (uint8_t)rnd(); g1[i] = g2[i] = (side == 2 && (rnd() & 3)) ? v : w; }
            }
            uint64_t r = reference_merge(to_gpu ? s1 : g1, to_gpu ? g1 : s1, h1, size, to_gpu);
            uint64_t n = ps5wl_mirror_merge(to_gpu ? s2 : g2, to_gpu ? g2 : s2, h2, size, to_gpu);
            assert(r == n && !memcmp(g1, g2, size) && !memcmp(s1, s2, size) && !memcmp(h1, h2, size));
        }
        free(g1); free(g2); free(s1); free(s2); free(h1); free(h2);
    }
    puts("virgl mirror merge: exact vs the scalar reference");
    if (argc > 1) {                                                                    /* R19 Superposition: 3.8 MB of blobs, a few KiB change per submit */
        const size_t size = 3790000, iters = 4000;
        uint8_t *src = calloc(1, size), *dst = calloc(1, size), *shadow = calloc(1, size);
        double t0 = now(); uint64_t sink = 0;
        for (size_t k = 0; k < iters; k++) { src[(k * 4099) % size] ^= 1; sink += reference_merge(src, dst, shadow, size, 1); }
        double t1 = now();
        for (size_t k = 0; k < iters; k++) { src[(k * 4099) % size] ^= 1; sink += ps5wl_mirror_merge(src, dst, shadow, size, 1); }
        double t2 = now();
        printf("scan 3.79 MB, 1 dirty byte/submit: scalar %.3f ms, vector %.3f ms (%.1fx) sink=%llu\n", (t1 - t0) * 1e3 / iters,
               (t2 - t1) * 1e3 / iters, (t1 - t0) / (t2 - t1), (unsigned long long)sink);
    }
    return 0;
}
