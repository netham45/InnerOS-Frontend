/* Unit test of vtest/gpud_res_trace.h: the `gpud res` lines' bucket and the transfer decode.
 * cc -std=gnu11 -Wall -Wextra -Werror -Igpu-server/vtest -o build/gpud/vtest-res-trace gpu-server/tests/vtest-res-trace.c && build/gpud/vtest-res-trace
 * Mutation: let the bucket refill past GPUD_RES_TRACE_BURST, forget to clear `skipped` in take, or swap the stride/layer-stride or src/offset fields of the COPY_TRANSFER3D decode, and the
 * asserts below fire. */
#include "gpud_res_trace.h"
#include <assert.h>
#include <string.h>

#define H(op, len) (((uint32_t)(len) << 16) | (op))
#define MAXCMD 64u

static void bucket(void)
{
    struct gpud_res_trace t;
    const uint64_t step = 1000u / GPUD_RES_TRACE_PER_S;     /* the time one line takes to come back */
    uint32_t i, printed = 0;

    memset(&t, 0, sizeof(t));
    /* the first look fills the bucket: a burst, then nothing until time passes */
    for (i = 0; i < GPUD_RES_TRACE_BURST + 10u; i++)
        if (gpud_res_trace_take(&t, 1000) != UINT32_MAX)
            printed++;
    assert(printed == GPUD_RES_TRACE_BURST);
    assert(t.skipped == 10u);
    assert(!gpud_res_trace_ready(&t, 1000));
    assert(!gpud_res_trace_ready(&t, 1000 + step - 1u));
    /* one step is one line; the line says how many were dropped before it */
    assert(gpud_res_trace_ready(&t, 1000 + step));
    assert(gpud_res_trace_take(&t, 1000 + step) == 10u);
    assert(t.skipped == 0u);
    assert(gpud_res_trace_take(&t, 1000 + step) == UINT32_MAX && t.skipped == 1u);
    /* an idle connection never holds more than the burst */
    assert(gpud_res_trace_ready(&t, 1000000));
    assert(t.tokens == GPUD_RES_TRACE_BURST);
    /* a clock that does not move forward adds nothing */
    t.tokens = 0;
    assert(!gpud_res_trace_ready(&t, 999000));
    /* PER_S lines in a second: not one fewer, not one more */
    t.at_ms = 5000;
    t.tokens = 0;
    for (i = 1; i <= GPUD_RES_TRACE_PER_S; i++)
        assert(gpud_res_trace_ready(&t, 5000 + i * step) && t.tokens == i);
}

struct got { struct gpud_xfer x[8]; uint32_t n; };
static void got_emit(void *ctx, const struct gpud_xfer *x)
{
    struct got *g = ctx;

    if (g->n < 8)
        g->x[g->n] = *x;
    g->n++;
}

static void decode(void)
{
    uint32_t dw[256], n = 0, k, seen;
    struct got g;
    char text[200];

    memset(dw, 0, sizeof(dw));
    /* [END_TRANSFERS pad of Mesa: its words look like transfers] [a COPY_TRANSFER3D to host] [a draw] [a TRANSFER3D from host] [a COPY_TRANSFER3D from host] */
    dw[n++] = H(GPUD_CCMD_END_TRANSFERS, 7);
    for (k = 0; k < 7; k++)
        dw[n++] = H(GPUD_CCMD_TRANSFER3D, 13);
    dw[n++] = H(GPUD_CCMD_COPY_TRANSFER3D, 14);
    { const uint32_t v[14] = { 17, 0, 0, 640, 0, 4, 8, 0, 100, 50, 1, 23, 4096, 1 }; memcpy(&dw[n], v, sizeof(v)); n += 14; }
    dw[n++] = H(8, 2); dw[n++] = 1; dw[n++] = 2;
    dw[n++] = H(GPUD_CCMD_TRANSFER3D, 13);
    { const uint32_t v[13] = { 31, 2, 0, 1000, 0, 0, 0, 0, 1000, 562, 1, 77, 2 }; memcpy(&dw[n], v, sizeof(v)); n += 13; }
    dw[n++] = H(GPUD_CCMD_COPY_TRANSFER3D, 14);
    { const uint32_t v[14] = { 18, 1, 0, 427, 0, 0, 0, 0, 427, 240, 1, 24, 16, 3 }; memcpy(&dw[n], v, sizeof(v)); n += 14; }
    dw[n++] = H(GPUD_CCMD_COPY_TRANSFER3D, 13);      /* a COPY_TRANSFER3D of the wrong length is not a transfer vrend would run */
    for (k = 0; k < 13; k++)
        dw[n++] = 9;

    memset(&g, 0, sizeof(g));
    seen = gpud_xfer_scan_batch(dw, n, MAXCMD, 8, got_emit, &g);
    assert(seen == 3 && g.n == 3);
    assert(g.x[0].op == GPUD_CCMD_COPY_TRANSFER3D && g.x[0].res == 17 && g.x[0].stride == 640 && g.x[0].x == 4 && g.x[0].y == 8 && g.x[0].w == 100 && g.x[0].h == 50 && g.x[0].d == 1);
    assert(g.x[0].src == 23 && g.x[0].offset == 4096 && g.x[0].flags == 1 && !g.x[0].from_host);
    assert(g.x[1].op == GPUD_CCMD_TRANSFER3D && g.x[1].res == 31 && g.x[1].level == 2 && g.x[1].stride == 1000 && g.x[1].w == 1000 && g.x[1].h == 562 && g.x[1].offset == 77 && g.x[1].from_host);
    assert(g.x[2].res == 18 && g.x[2].stride == 427 && g.x[2].src == 24 && g.x[2].offset == 16 && g.x[2].flags == 3 && g.x[2].from_host);
    /* at most `max` of each class are reported, all are counted: with max 1 the second COPY_TRANSFER3D is dropped, the texture TRANSFER3D between them is not */
    memset(&g, 0, sizeof(g));
    assert(gpud_xfer_scan_batch(dw, n, MAXCMD, 1, got_emit, &g) == 3 && g.n == 2 && g.x[0].res == 17 && g.x[1].res == 31);
    assert(gpud_xfer_kind(&g.x[0]) == GPUD_RES_XFER_COPY && gpud_xfer_kind(&g.x[1]) == GPUD_RES_XFER_TEX);
    {   /* a dozen hoisted small buffer writes do not hide the copy behind them (the first sampler printed the first four transfers of a batch) */
        uint32_t big[16 * 14 + 16], m = 0, i;

        for (i = 0; i < 12; i++) {
            const uint32_t v[13] = { 100 + i, 0, 0, 0, 0, 0, 0, 0, 64, 1, 1, 0, 1 };

            big[m++] = H(GPUD_CCMD_TRANSFER3D, 13);
            memcpy(&big[m], v, sizeof(v)), m += 13;
        }
        big[m++] = H(GPUD_CCMD_COPY_TRANSFER3D, 14);
        { const uint32_t v[14] = { 17, 0, 0, 640, 0, 0, 0, 0, 100, 50, 1, 23, 0, 1 }; memcpy(&big[m], v, sizeof(v)); m += 14; }
        memset(&g, 0, sizeof(g));
        assert(gpud_xfer_scan_batch(big, m, MAXCMD, 4, got_emit, &g) == 13 && g.n == 5 && g.x[4].op == GPUD_CCMD_COPY_TRANSFER3D);
        assert(gpud_xfer_kind(&g.x[0]) == GPUD_RES_XFER_BUF);
    }
    /* a stream cut inside a command reports what lay before the cut */
    memset(&g, 0, sizeof(g));
    assert(gpud_xfer_scan_batch(dw, 8u + 15u + 3u + 6u, MAXCMD, 8, got_emit, &g) == 1 && g.n == 1);
    gpud_xfer_text(text, sizeof(text), &g.x[0]);
    assert(strstr(text, "op=COPY_TRANSFER3D res=17 to-host") && strstr(text, "box=4,8,0+100x50x1") && strstr(text, "stride=640") && strstr(text, "src=23 off=4096 flags=0x1"));
    {   /* TRANSFER3D's direction word: 1 = to host, 2 = from host (VIRGL_TRANSFER_TO_HOST / VIRGL_TRANSFER_FROM_HOST) */
        uint32_t one[14] = { H(GPUD_CCMD_TRANSFER3D, 13), 5, 0, 0, 0, 0, 0, 0, 0, 64, 1, 1, 0, 1 };
        struct gpud_xfer x;

        assert(gpud_xfer_decode(one, 0, GPUD_CCMD_TRANSFER3D, 13, &x) && !x.from_host && x.res == 5 && x.w == 64);
        one[13] = 2;
        assert(gpud_xfer_decode(one, 0, GPUD_CCMD_TRANSFER3D, 13, &x) && x.from_host);
    }
    assert(gpud_xfer_text(text, 1, &g.x[0]) == 0 && text[0] == '\0');
    assert(gpud_xfer_text(text, 20, &g.x[0]) == 19);
}

int main(void)
{
    bucket();
    decode();
    return 0;
}
