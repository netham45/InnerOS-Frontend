/* Reconciliation of a persistent GL buffer between the guest-visible bytes (shm / pool slice), the GL mapping (gpu) and the shadow
 * (the last value reconciled in each byte).  Header-only so that tests/virgl-mirror.c checks it against the scalar reference. */
#ifndef PS5WL_VIRGL_MIRROR_H
#define PS5WL_VIRGL_MIRROR_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#if defined(__x86_64__)
#include <cpuid.h>
#include <immintrin.h>
#endif

/* Unchanged data is the overwhelmingly common case (a 4 MiB streaming ring changes in a few KiB per submit): compare in large
 * vector strides first and look at single bytes only inside a block that differs. */
#define PS5WL_MIRROR_BLOCK 1024u

#if defined(__x86_64__)
__attribute__((target("avx2"))) static int ps5wl_mirror_equal_avx2(const uint8_t *a, const uint8_t *b, size_t n)
{
    size_t i = 0;
    for (; i + 128 <= n; i += 128) {
        __m256i x0 = _mm256_xor_si256(_mm256_loadu_si256((const __m256i *)(a + i)), _mm256_loadu_si256((const __m256i *)(b + i)));
        __m256i x1 = _mm256_xor_si256(_mm256_loadu_si256((const __m256i *)(a + i + 32)), _mm256_loadu_si256((const __m256i *)(b + i + 32)));
        __m256i x2 = _mm256_xor_si256(_mm256_loadu_si256((const __m256i *)(a + i + 64)), _mm256_loadu_si256((const __m256i *)(b + i + 64)));
        __m256i x3 = _mm256_xor_si256(_mm256_loadu_si256((const __m256i *)(a + i + 96)), _mm256_loadu_si256((const __m256i *)(b + i + 96)));
        __m256i o = _mm256_or_si256(_mm256_or_si256(x0, x1), _mm256_or_si256(x2, x3));
        if (!_mm256_testz_si256(o, o)) return 0;
    }
    return memcmp(a + i, b + i, n - i) == 0;
}

static int ps5wl_mirror_equal_sse2(const uint8_t *a, const uint8_t *b, size_t n)
{
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m128i x0 = _mm_xor_si128(_mm_loadu_si128((const __m128i *)(a + i)), _mm_loadu_si128((const __m128i *)(b + i)));
        __m128i x1 = _mm_xor_si128(_mm_loadu_si128((const __m128i *)(a + i + 16)), _mm_loadu_si128((const __m128i *)(b + i + 16)));
        __m128i x2 = _mm_xor_si128(_mm_loadu_si128((const __m128i *)(a + i + 32)), _mm_loadu_si128((const __m128i *)(b + i + 32)));
        __m128i x3 = _mm_xor_si128(_mm_loadu_si128((const __m128i *)(a + i + 48)), _mm_loadu_si128((const __m128i *)(b + i + 48)));
        __m128i o = _mm_or_si128(_mm_or_si128(x0, x1), _mm_or_si128(x2, x3));
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(o, _mm_setzero_si128())) != 0xffff) return 0;
    }
    return memcmp(a + i, b + i, n - i) == 0;
}

/* AVX2 only when the CPU has it AND the OS saves YMM state (OSXSAVE + XCR0 bits 1,2). */
static int ps5wl_mirror_have_avx2(void)
{
    static int have = -1;
    if (have < 0) {
        unsigned a, b, c, d;
        have = 0;
        if (__get_cpuid(1, &a, &b, &c, &d) && (c & (1u << 27)) && (c & (1u << 28))) {
            unsigned lo, hi;
            __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
            if ((lo & 6u) == 6u && __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & (1u << 5))) have = 1;
        }
    }
    return have;
}
#endif

static inline int ps5wl_mirror_equal(const uint8_t *a, const uint8_t *b, size_t n)
{
#if defined(__x86_64__)
    return ps5wl_mirror_have_avx2() ? ps5wl_mirror_equal_avx2(a, b, n) : ps5wl_mirror_equal_sse2(a, b, n);
#else
    return memcmp(a, b, n) == 0;
#endif
}

/* Bytes of [from,to) where src differs from the shadow are written to dst unless the other side changed dst's byte since the last
 * reconciliation (then the other side wins); the shadow takes src.  Returns the number of bytes copied to dst. */
static inline uint64_t ps5wl_mirror_range(const uint8_t *src, uint8_t *dst, uint8_t *shadow, size_t from, size_t to, int to_gpu)
{
    uint64_t copied = 0;
    size_t i = from;
    for (; i + sizeof(uint64_t) <= to; i += sizeof(uint64_t)) {
        uint64_t old_word, new_word;
        memcpy(&old_word, shadow + i, sizeof(old_word));
        memcpy(&new_word, src + i, sizeof(new_word));
        if (old_word == new_word) continue;
        for (size_t j = i; j < i + sizeof(uint64_t); j++) {
            if (src[j] == shadow[j]) continue;
            if (to_gpu || dst[j] == shadow[j]) {
                dst[j] = src[j];
                copied++;
            }
            shadow[j] = src[j];
        }
    }
    for (; i < to; i++) {
        if (src[i] == shadow[i]) continue;
        if (to_gpu || dst[i] == shadow[i]) {
            dst[i] = src[i];
            copied++;
        }
        shadow[i] = src[i];
    }
    return copied;
}

static inline uint64_t ps5wl_mirror_merge(const uint8_t *src, uint8_t *dst, uint8_t *shadow, size_t size, int to_gpu)
{
    uint64_t copied = 0;
    for (size_t at = 0; at < size; at += PS5WL_MIRROR_BLOCK) {
        const size_t n = size - at < PS5WL_MIRROR_BLOCK ? size - at : PS5WL_MIRROR_BLOCK;
        if (ps5wl_mirror_equal(src + at, shadow + at, n)) continue;
        copied += ps5wl_mirror_range(src, dst, shadow, at, at + n, to_gpu);
    }
    return copied;
}

#endif
