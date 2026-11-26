/* RESOURCE_ATTACH_RUNS (0x10A) request shape, shared by gpud and its host
 * test. The core sends (docs/PS5_ZERO_STAGING_BACKING.md):
 *   [global id, TOTAL runs, START index, n] + n * (frame offset lo, frame offset hi, length)
 * Total comes before start; reading them the other way round refused every
 * resource on the console (g37). */
#ifndef PS5WL_GPUD_PS5_ATTACH_RUNS_WIRE_H
#define PS5WL_GPUD_PS5_ATTACH_RUNS_WIRE_H

#include <stdbool.h>
#include <stdint.h>

#define PS5WL_ATTACH_RUNS_CHUNK_MAX 128u

struct ps5wl_attach_runs_req {
    uint32_t id, total, start, count;
    const uint32_t *runs; /* count * 3 words */
};

static inline bool ps5wl_attach_runs_decode(const uint32_t *p, unsigned words,
                                            uint32_t max_total,
                                            struct ps5wl_attach_runs_req *out)
{
    if (words < 7 || (words - 4u) % 3u) return false;
    uint32_t total = p[1], start = p[2], count = p[3];
    if (!total || total > max_total || !count || count > PS5WL_ATTACH_RUNS_CHUNK_MAX ||
        words != 4u + count * 3u || start > total || count > total - start)
        return false;
    *out = (struct ps5wl_attach_runs_req){.id = p[0], .total = total, .start = start,
                                          .count = count, .runs = p + 4};
    return true;
}
#endif
