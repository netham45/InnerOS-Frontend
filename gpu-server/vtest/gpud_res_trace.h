/* The lifetime of a guest GL resource, one bounded line per event: `gpud res create|attach|unref|xfer`.
 *
 * Why: a Spotify session's video (a new texture and staging buffer per frame, a COPY_TRANSFER3D each, 50 resources and 200 transfers a second) corrupts, and the log held the census
 * (a line the first time a shape appears) and the refusals, nothing of what the guest actually did with its resources: which formats and sizes, which strides and staging offsets, how
 * many runs the backing had, how long a resource lived.  Every guest resource id is global (the kernel recycles the lowest free one), so the lines of one id join on `id=` and `serial=`
 * (creation order, never reused) with the guest-res / res-shape census, the refusal lines and the core's counters.
 *
 * Bounded: a token bucket per connection and kind of line (create, attach, unref, xfer: the 50 creates a second of a video must not starve the transfers), GPUD_RES_TRACE_BURST lines at
 * once, then GPUD_RES_TRACE_PER_S a second, the dropped lines counted into `skipped=` of the next one of the kind.  The
 * submit stream is walked only while the connection has tokens, and at most GPUD_RES_TRACE_XFERS transfers of one batch are printed.  Pure helpers: no allocation, no locks, no logging
 * (tests/vtest-res-trace.c drives them); a bucket belongs to its connection's thread. */
#ifndef PS5WL_GPUD_RES_TRACE_H
#define PS5WL_GPUD_RES_TRACE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#include "gpud_submit_diag.h"

#define GPUD_RES_TRACE_BURST 32u        /* lines of one kind a connection may print at once */
#define GPUD_RES_TRACE_PER_S 4u         /* lines of one kind a second after that */
#define GPUD_RES_TRACE_XFERS 4u         /* transfers of one batch that are printed */

/* The kinds of line, one token bucket each: the object lifetime (create, attach, unref), the transfers of a submit stream by class (COPY_TRANSFER3D; TRANSFER3D of a texture or a large buffer;
 * the small 1-D buffer writes), and the transfers the core sends on its own (vtest TRANSFER_PUT / TRANSFER_GET, a guest's TRANSFER_TO_HOST_3D / FROM_HOST_3D). */
enum { GPUD_RES_CREATE, GPUD_RES_ATTACH, GPUD_RES_UNREF, GPUD_RES_XFER_COPY, GPUD_RES_XFER_TEX, GPUD_RES_XFER_BUF, GPUD_RES_VTEST, GPUD_RES_KINDS };

struct gpud_res_trace {
    uint64_t at_ms;                     /* the last refill */
    uint32_t tokens;                    /* lines that may be printed now */
    uint32_t skipped;                   /* lines not printed since the last one that was */
    uint32_t started;                   /* the bucket has been filled once */
};

static inline uint64_t gpud_res_trace_now_us(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/* Refills the bucket to `now_ms`; true when a line may be printed. */
static inline bool gpud_res_trace_ready(struct gpud_res_trace *t, uint64_t now_ms)
{
    if (!t->started) {
        t->started = 1;
        t->at_ms = now_ms;
        t->tokens = GPUD_RES_TRACE_BURST;
    } else if (now_ms > t->at_ms) {
        const uint64_t add = (now_ms - t->at_ms) * GPUD_RES_TRACE_PER_S / 1000u;

        if (add != 0) {
            t->tokens = t->tokens + add >= GPUD_RES_TRACE_BURST ? GPUD_RES_TRACE_BURST : t->tokens + (uint32_t)add;
            t->at_ms += add * 1000u / GPUD_RES_TRACE_PER_S;
        }
    }
    return t->tokens != 0;
}

/* Spends a token for the line about to be printed and returns how many lines were dropped before it (the caller prints `skipped=`).  Without a token: counts the drop and returns
 * UINT32_MAX (print nothing). */
static inline uint32_t gpud_res_trace_take(struct gpud_res_trace *t, uint64_t now_ms)
{
    uint32_t skipped;

    if (!gpud_res_trace_ready(t, now_ms)) {
        t->skipped++;
        return UINT32_MAX;
    }
    t->tokens--;
    skipped = t->skipped;
    t->skipped = 0;
    return skipped;
}

/* One TRANSFER3D (43) or COPY_TRANSFER3D (45), decoded exactly as vrend_decode_transfer3d / vrend_decode_copy_transfer3d read it (virgl_protocol.h):
 *   TRANSFER3D       [hdr][res][level][usage][stride][layer_stride][x][y][z][w][h][d][offset][direction]            13 dwords, direction 1 = to host, 2 = from host
 *   COPY_TRANSFER3D  [hdr][dst][level][usage][stride][layer_stride][x][y][z][w][h][d][src][src_offset][flags]       14 dwords, flags bit 0 = synchronized, bit 1 = read from host */
struct gpud_xfer {
    uint32_t op, res, level, stride, layer_stride, x, y, z, w, h, d, src, offset, flags;
    bool from_host;
};

static inline bool gpud_xfer_decode(const uint32_t *dw, uint32_t off, uint32_t op, uint32_t len, struct gpud_xfer *x)
{
    const uint32_t *v = dw + off + 1u;

    if (op == GPUD_CCMD_TRANSFER3D && len == 13u) {
        *x = (struct gpud_xfer){ op, v[0], v[1], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], 0, v[11], v[12], v[12] == 2u };
        return true;
    }
    if (op == GPUD_CCMD_COPY_TRANSFER3D && len == 14u) {
        *x = (struct gpud_xfer){ op, v[0], v[1], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13], (v[13] & 2u) != 0 };
        return true;
    }
    return false;
}

static inline size_t gpud_xfer_text(char *out, size_t cap, const struct gpud_xfer *x)
{
    int n;

    if (cap == 0)
        return 0;
    n = snprintf(out, cap, "op=%s res=%u %s lvl=%u box=%u,%u,%u+%ux%ux%u stride=%u layer_stride=%u src=%u off=%u flags=%#x",
                 x->op == GPUD_CCMD_TRANSFER3D ? "TRANSFER3D" : "COPY_TRANSFER3D", x->res, x->from_host ? "from-host" : "to-host", x->level, x->x, x->y, x->z, x->w, x->h, x->d, x->stride,
                 x->layer_stride, x->op == GPUD_CCMD_TRANSFER3D ? x->res : x->src, x->offset, x->flags);
    if (n < 0)
        return 0;
    return (size_t)n >= cap ? cap - 1u : (size_t)n;
}

/* The class of a transfer decides which bucket its line is charged to: a batch's hoisted 1-D buffer writes (vertex and uniform data, a dozen a batch) must not use up the lines of the video
 * frames' COPY_TRANSFER3D and texture TRANSFER3D, which the first version of this sampler (the first four transfers of a batch) hid. */
static inline unsigned gpud_xfer_kind(const struct gpud_xfer *x)
{
    if (x->op == GPUD_CCMD_COPY_TRANSFER3D)
        return GPUD_RES_XFER_COPY;
    return x->h > 1u || x->d > 1u || x->level != 0 || x->w >= 4096u ? GPUD_RES_XFER_TEX : GPUD_RES_XFER_BUF;
}

/* The transfers of a batch in stream order: `emit(ctx, &xfer)` for each, at most `max` of each class; returns how many the batch holds (a batch the walk cannot parse to its end reports what
 * lay before the stop). */
struct gpud_xfer_scan {
    void (*emit)(void *, const struct gpud_xfer *);
    void *ctx;
    const uint32_t *dw;
    uint32_t max, seen, emitted[GPUD_RES_KINDS];
};

static inline void gpud_xfer_scan_emit(void *ctx, uint32_t off, uint32_t op, uint32_t len)
{
    struct gpud_xfer_scan *s = ctx;
    struct gpud_xfer x;

    if ((op != GPUD_CCMD_TRANSFER3D && op != GPUD_CCMD_COPY_TRANSFER3D) || !gpud_xfer_decode(s->dw, off, op, len, &x))
        return;
    if (s->emitted[gpud_xfer_kind(&x)] < s->max) {
        s->emitted[gpud_xfer_kind(&x)]++;
        s->emit(s->ctx, &x);
    }
    s->seen++;
}

static inline uint32_t gpud_xfer_scan_batch(const uint32_t *dw, uint32_t words, uint32_t max_cmd, uint32_t max, void (*emit)(void *, const struct gpud_xfer *), void *ctx)
{
    struct gpud_xfer_scan s = { emit, ctx, dw, max, 0, { 0 } };

    gpud_stream_walk(dw, words, max_cmd, gpud_xfer_scan_emit, &s);
    return s.seen;
}

#endif
