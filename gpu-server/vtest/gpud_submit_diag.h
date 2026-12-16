/* What a rejected virgl SUBMIT_CMD2 (renderer_rc != 0, status 22 = EINVAL) leaves behind.
 *
 * The guest's Steam GL context was quarantined by the core after four rejections, the first of which started with the header 0x03ff002c, and nothing in the log said why: the stream, its
 * length, vrend's reason and the pieces the core had cut the guest's stream into were all gone.  The helpers here are pure (no allocation, no locks, no logging) so the rejection path can
 * format them without touching the renderer again, and tests/vtest-submit-diag.c can drive them:
 *   - gpud_msgs_*       the last vrend log lines of the submitting thread (virgl_renderer_submit_cmd decodes on the caller's thread, so a thread-local ring is exact): "context error reported
 *                       .. <reason> <value>", "context N failed to dispatch <command>: 22", "Illegal resource ..." -- the reason vrend gives for the EINVAL;
 *   - gpud_hist_*       the last GPUD_DIAG_HIST SUBMIT_CMD2 batches of the connection (words, first dword, result): the core splits a guest stream at every TRANSFER3D (43) / COPY_TRANSFER3D (45)
 *                       it cannot leave in place, so consecutive batches ARE the split boundaries it used;
 *   - gpud_stream_walk  the command boundaries inside the rejected batch, walked exactly as vrend_decode_block walks them (header = dw[off]; len = header >> 16; cmd = header & 0xff; the next
 *                       command is at off + len + 1).  A batch the core cut inside a command ends in GPUD_WALK_OVERRUN at the cut; a batch that is whole ends GPUD_WALK_EXACT.
 *
 * 0x03ff002c is NOT a mis-split by itself: it is opcode 44 (VIRGL_CCMD_END_TRANSFERS) with length 1023, Mesa's pad over the 1024-dword region (VIRGL_MAX_TBUF_DWORDS) it reserves at the head of
 * every command buffer for the transfers it hoists (virgl_transfer_queue_clear + virgl_encode_end_transfers): [queued TRANSFER3Ds][END_TRANSFERS len = 1023 - their size][1023 - .. words of
 * whatever was in the buffer].  A stream that queued no transfer starts with exactly that header; vrend skips the pad as one command (vrend_decode_dummy), and so must any splitter. */
#ifndef PS5WL_GPUD_SUBMIT_DIAG_H
#define PS5WL_GPUD_SUBMIT_DIAG_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define GPUD_DIAG_DWORDS 32u            /* dwords of the rejected stream that are logged */
#define GPUD_DIAG_WALK 12u              /* command boundaries that are logged */
#define GPUD_DIAG_HIST 4u               /* earlier batches of the connection that are remembered */
#define GPUD_DIAG_MSG 128u              /* bytes of one vrend message that are kept */
#define GPUD_DIAG_MSGS 3u               /* vrend messages that are kept (newest) */

#define GPUD_CCMD_TRANSFER3D 43u
#define GPUD_CCMD_END_TRANSFERS 44u
#define GPUD_CCMD_COPY_TRANSFER3D 45u

/* ---- vrend's own words ---- */
struct gpud_msgs {
    char m[GPUD_DIAG_MSGS][GPUD_DIAG_MSG];
    unsigned n;                         /* messages ever added since the last clear; m[(n - 1) % GPUD_DIAG_MSGS] is the newest */
};

static inline void gpud_msgs_clear(struct gpud_msgs *t)
{
    t->n = 0;
}

/* One log message (any trailing newline dropped, cut to GPUD_DIAG_MSG - 1 bytes). */
static inline void gpud_msgs_add(struct gpud_msgs *t, const char *message)
{
    char *slot = t->m[t->n % GPUD_DIAG_MSGS];
    size_t n = strlen(message);

    while (n != 0 && (message[n - 1] == '\n' || message[n - 1] == '\r'))
        n--;
    if (n >= GPUD_DIAG_MSG)
        n = GPUD_DIAG_MSG - 1u;
    memcpy(slot, message, n);
    slot[n] = '\0';
    t->n++;
}

/* The kept messages, oldest first, joined with " | ".  "(none)" when vrend said nothing. */
static inline size_t gpud_msgs_text(char *out, size_t cap, const struct gpud_msgs *t)
{
    size_t at = 0;
    unsigned kept = t->n < GPUD_DIAG_MSGS ? t->n : GPUD_DIAG_MSGS, i;

    if (cap == 0)
        return 0;
    out[0] = '\0';
    if (kept == 0)
        return (size_t)snprintf(out, cap, "(none)") < cap ? 6u : cap - 1u;
    for (i = 0; i < kept && at + 1u < cap; i++) {
        unsigned idx = (t->n - kept + i) % GPUD_DIAG_MSGS;
        int w = snprintf(out + at, cap - at, "%s%s", i != 0 ? " | " : "", t->m[idx]);

        if (w < 0)
            break;
        at += (size_t)w < cap - at ? (size_t)w : cap - at - 1u;
    }
    return at;
}

/* ---- the batches before the rejected one ---- */
struct gpud_submit_hist {
    uint32_t n;                         /* batches ever pushed */
    uint32_t words[GPUD_DIAG_HIST];     /* [0] = newest */
    uint32_t first[GPUD_DIAG_HIST];
    int rc[GPUD_DIAG_HIST];
};

static inline void gpud_hist_push(struct gpud_submit_hist *h, uint32_t words, uint32_t first, int rc)
{
    unsigned i;

    for (i = GPUD_DIAG_HIST - 1u; i > 0; i--) {
        h->words[i] = h->words[i - 1u];
        h->first[i] = h->first[i - 1u];
        h->rc[i] = h->rc[i - 1u];
    }
    h->words[0] = words;
    h->first[0] = first;
    h->rc[0] = rc;
    h->n++;
}

/* "words/first/rc, ..." newest first; "(none)" for a connection whose first batch this is. */
static inline size_t gpud_hist_text(char *out, size_t cap, const struct gpud_submit_hist *h)
{
    size_t at = 0;
    unsigned kept = h->n < GPUD_DIAG_HIST ? h->n : GPUD_DIAG_HIST, i;

    if (cap == 0)
        return 0;
    out[0] = '\0';
    if (kept == 0)
        return (size_t)snprintf(out, cap, "(none)") < cap ? 6u : cap - 1u;
    for (i = 0; i < kept && at + 1u < cap; i++) {
        int w = snprintf(out + at, cap - at, "%s%u/%#x/%d", i != 0 ? " " : "", h->words[i], h->first[i], h->rc[i]);

        if (w < 0)
            break;
        at += (size_t)w < cap - at ? (size_t)w : cap - at - 1u;
    }
    return at;
}

/* ---- the command boundaries of one batch ---- */
enum { GPUD_WALK_EXACT = 0, GPUD_WALK_OVERRUN, GPUD_WALK_BAD_OPCODE };

struct gpud_walk {
    uint32_t cmds;                      /* commands that lie whole inside the batch */
    uint32_t transfers;                 /* of them TRANSFER3D / COPY_TRANSFER3D */
    uint32_t end;                       /* dword offset at which the walk stopped (== words when it ended on a boundary) */
    uint32_t verdict;                   /* GPUD_WALK_* */
    uint32_t bad_hdr;                   /* the header the walk stopped on (OVERRUN / BAD_OPCODE) */
};

/* The walk, calling `emit(ctx, off, opcode, len)` for every whole command (emit may be NULL). */
static inline struct gpud_walk gpud_stream_walk(const uint32_t *dw, uint32_t words, uint32_t max_cmd,
                                                void (*emit)(void *, uint32_t, uint32_t, uint32_t), void *ctx)
{
    struct gpud_walk w;
    uint32_t off = 0;

    memset(&w, 0, sizeof(w));
    while (off < words) {
        uint32_t hdr = dw[off], len = hdr >> 16, op = hdr & 0xffu;

        if (op >= max_cmd) {
            w.verdict = GPUD_WALK_BAD_OPCODE;
            w.bad_hdr = hdr;
            break;
        }
        if ((uint64_t)off + len + 1u > words) {
            w.verdict = GPUD_WALK_OVERRUN;
            w.bad_hdr = hdr;
            break;
        }
        if (emit != NULL)
            emit(ctx, off, op, len);
        w.cmds++;
        if (op == GPUD_CCMD_TRANSFER3D || op == GPUD_CCMD_COPY_TRANSFER3D)
            w.transfers++;
        off += len + 1u;
    }
    w.end = off;
    return w;
}

struct gpud_walk_text {
    char *out;
    size_t cap, at;
    uint32_t shown;
    uint32_t last_off, last_op, last_len;
};

static inline void gpud_walk_text_emit(void *ctx, uint32_t off, uint32_t op, uint32_t len)
{
    struct gpud_walk_text *t = ctx;

    t->last_off = off;
    t->last_op = op;
    t->last_len = len;
    if (t->shown < GPUD_DIAG_WALK && t->at + 1u < t->cap) {
        int w = snprintf(t->out + t->at, t->cap - t->at, "%s%u:op%u/len%u", t->shown != 0 ? " " : "", off, op, len);

        if (w > 0)
            t->at += (size_t)w < t->cap - t->at ? (size_t)w : t->cap - t->at - 1u;
    }
    t->shown++;
}

/* "cmds=N transfers=T end=E/W verdict=exact|overrun|bad-opcode [off:opX/lenY ... (+K more) last=off:opX/lenY] stop_hdr=0x..".  Returns the length written. */
static inline size_t gpud_walk_text(char *out, size_t cap, const uint32_t *dw, uint32_t words, uint32_t max_cmd)
{
    static const char *const verdict[] = { "exact", "overrun", "bad-opcode" };
    char list[256];
    struct gpud_walk_text t = { list, sizeof(list), 0, 0, 0, 0, 0 };
    struct gpud_walk w;
    int n;

    if (cap == 0)
        return 0;
    list[0] = '\0';
    w = gpud_stream_walk(dw, words, max_cmd, gpud_walk_text_emit, &t);
    n = snprintf(out, cap, "cmds=%u transfers=%u end=%u/%u verdict=%s [%s",
                 w.cmds, w.transfers, w.end, words, verdict[w.verdict], list);
    if (n < 0)
        return 0;
    if ((size_t)n >= cap)
        return cap - 1u;
    if (t.shown > GPUD_DIAG_WALK) {
        int m = snprintf(out + n, cap - (size_t)n, " (+%u more) last=%u:op%u/len%u", t.shown - GPUD_DIAG_WALK, t.last_off, t.last_op, t.last_len);

        if (m > 0)
            n += (size_t)m < cap - (size_t)n ? m : (int)(cap - (size_t)n - 1u);
    }
    if (w.verdict != GPUD_WALK_EXACT) {
        int m = snprintf(out + n, cap - (size_t)n, " stop@%u hdr=%#x", w.end, w.bad_hdr);

        if (m > 0)
            n += (size_t)m < cap - (size_t)n ? m : (int)(cap - (size_t)n - 1u);
    }
    {
        int m = snprintf(out + n, cap - (size_t)n, "]");

        if (m > 0)
            n += (size_t)m < cap - (size_t)n ? m : (int)(cap - (size_t)n - 1u);
    }
    return (size_t)n;
}

/* "0x03ff002c 0x00000000 ..." the first min(words, GPUD_DIAG_DWORDS) dwords. */
static inline size_t gpud_dwords_text(char *out, size_t cap, const uint32_t *dw, uint32_t words)
{
    size_t at = 0;
    uint32_t n = words < GPUD_DIAG_DWORDS ? words : GPUD_DIAG_DWORDS, i;

    if (cap == 0)
        return 0;
    out[0] = '\0';
    for (i = 0; i < n && at + 1u < cap; i++) {
        int w = snprintf(out + at, cap - at, "%s0x%08x", i != 0 ? " " : "", dw[i]);

        if (w < 0)
            break;
        at += (size_t)w < cap - at ? (size_t)w : cap - at - 1u;
    }
    return at;
}

#endif /* PS5WL_GPUD_SUBMIT_DIAG_H */
