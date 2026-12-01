/* PS5-only vrend/Zink spans use one invariant TSC timebase. No hot-path
 * allocation, shared counters, or logging in a decoder/driver callback. */
#ifndef GPUD_SUBMIT_TRACE_H
#define GPUD_SUBMIT_TRACE_H

#include <stdint.h>
#include <string.h>

#define GST_CCMD_N 256u                 /* 8-bit VIRGL_CCMD wire opcode */
#define GST_NATIVE_N 32u
#define GST_ROWS (GST_CCMD_N + GST_NATIVE_N)
#define GST_TOP_SPANS 4u
#define GST_TOP_BATCHES 4u

typedef void (*gst_sink)(void *, unsigned, const char *, unsigned, uint64_t, uint64_t);

struct gst_span {
    const char *name;
    uint64_t start, ticks;
    unsigned id, arg;
};

struct gst_count {
    const char *name;
    uint64_t count, ticks, max;
};

struct gst_batch {
    uint64_t start, ticks;
    unsigned ctx, wire_ctx, op, words;
    char context[16];
    struct gst_span ccmd[GST_TOP_SPANS], native[GST_TOP_SPANS];
};

struct gst_local {
    struct gst_batch batch;
    struct gst_count rows[GST_ROWS];
    uint64_t seen[(GST_ROWS + 63u) / 64u];
};

struct gst_window {
    struct gst_count rows[GST_ROWS];
    struct gst_batch top[GST_TOP_BATCHES];
    uint64_t batches;
};

static inline void
gst_begin(struct gst_local *l, unsigned ctx, unsigned wire_ctx, unsigned op, unsigned words, uint64_t start)
{
    memset(l->seen, 0, sizeof(l->seen));
    l->batch = (struct gst_batch){ .start = start, .ctx = ctx, .wire_ctx = wire_ctx, .op = op, .words = words };
}

static inline void
gst_note(struct gst_local *l, unsigned slot, struct gst_span *top, unsigned id,
         const char *name, unsigned arg, uint64_t start, uint64_t end)
{
    if (end < start)
        return;
    const uint64_t ticks = end - start, bit = 1ull << (slot % 64u);
    uint64_t *seen = &l->seen[slot / 64u];
    struct gst_count *r = &l->rows[slot];
    if (!(*seen & bit)) {
        *seen |= bit;
        *r = (struct gst_count){ name, 0, 0, 0 };
    }
    ++r->count;
    r->ticks += ticks;
    if (ticks > r->max)
        r->max = ticks;
    if (ticks <= top[GST_TOP_SPANS - 1u].ticks)
        return;
    unsigned i = GST_TOP_SPANS - 1u;
    while (i && ticks > top[i - 1u].ticks) {
        top[i] = top[i - 1u];
        i--;
    }
    top[i] = (struct gst_span){ name, start, ticks, id, arg };
}

static inline void
gst_ccmd(void *opaque, unsigned id, const char *name, unsigned arg, uint64_t start, uint64_t end)
{
    struct gst_local *l = opaque;
    if (id < GST_CCMD_N)
        gst_note(l, id, l->batch.ccmd, id, name, arg, start, end);
    else if (id - GST_CCMD_N < GST_NATIVE_N)
        gst_note(l, id, l->batch.native, id - GST_CCMD_N, name, arg, start, end);
}

static inline void
gst_native(void *opaque, unsigned id, const char *name, unsigned arg, uint64_t start, uint64_t end)
{
    struct gst_local *l = opaque;
    if (id < GST_NATIVE_N)
        gst_note(l, GST_CCMD_N + id, l->batch.native, id, name, arg, start, end);
}

/* Called under the window lock, after timing and outside the renderer lock. */
static inline void
gst_merge(struct gst_window *w, struct gst_local *l, const char *context, uint64_t end)
{
    if (end < l->batch.start)
        return;
    w->batches++;
    for (unsigned j = 0; j < sizeof(l->seen) / sizeof(l->seen[0]); j++) {
        for (uint64_t bits = l->seen[j]; bits; bits &= bits - 1) {
            unsigned i = j * 64u + (unsigned)__builtin_ctzll(bits);
            const struct gst_count *s = &l->rows[i];
            struct gst_count *d = &w->rows[i];
            d->name = s->name;
            d->count += s->count;
            d->ticks += s->ticks;
            if (s->max > d->max)
                d->max = s->max;
        }
    }
    const uint64_t ticks = end - l->batch.start;
    if (ticks <= w->top[GST_TOP_BATCHES - 1u].ticks)
        return;
    unsigned i = GST_TOP_BATCHES - 1u;
    while (i && ticks > w->top[i - 1u].ticks) {
        w->top[i] = w->top[i - 1u];
        i--;
    }
    l->batch.ticks = ticks;
    for (unsigned k = 0; k + 1 < sizeof(l->batch.context) && context[k]; k++)
        l->batch.context[k] = context[k];
    w->top[i] = l->batch;
}

#endif
