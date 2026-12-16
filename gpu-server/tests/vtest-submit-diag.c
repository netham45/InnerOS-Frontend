/* Unit test of vtest/gpud_submit_diag.h: what a rejected virgl SUBMIT_CMD2 logs.
 * cc -std=gnu11 -Wall -Wextra -Werror -Igpu-server/vtest -o build/gpud/vtest-submit-diag gpu-server/tests/vtest-submit-diag.c && build/gpud/vtest-submit-diag
 * Mutation: make gpud_stream_walk step `len` instead of `len + 1` dwords, or stop skipping an END_TRANSFERS pad as one command, and the walk asserts below fire. */
#include "gpud_submit_diag.h"
#include <assert.h>

#define MAXCMD 64u
#define H(op, len) (((uint32_t)(len) << 16) | (op))

/* A Mesa command buffer that queued no transfer: [END_TRANSFERS len 1023][1023 dwords of whatever the reserved region held][commands].  The pad deliberately contains dwords that look
 * like commands (a TRANSFER3D header, a COPY_TRANSFER3D header, a bad opcode): a splitter or a walk that reads inside the pad mis-splits the stream. */
static uint32_t build_pad_stream(uint32_t *dw, uint32_t transfers_after)
{
    uint32_t n = 0, i;

    dw[n++] = 0x03ff002cu;
    for (i = 0; i < 1023; i++)
        dw[n++] = i % 3 == 0 ? H(GPUD_CCMD_TRANSFER3D, 13) : i % 3 == 1 ? H(GPUD_CCMD_COPY_TRANSFER3D, 14) : 0xdeadbeefu;
    dw[n++] = H(8, 2); dw[n++] = 1; dw[n++] = 2;                         /* a draw: 3 dwords */
    for (i = 0; i < transfers_after; i++) {
        uint32_t k;

        dw[n++] = H(GPUD_CCMD_TRANSFER3D, 13);
        for (k = 0; k < 13; k++)
            dw[n++] = 100 + k;
    }
    dw[n++] = H(1, 1); dw[n++] = 7;
    return n;
}

struct rec { uint32_t off[64], op[64], len[64], n; };
static void rec_emit(void *ctx, uint32_t off, uint32_t op, uint32_t len)
{
    struct rec *r = ctx;

    if (r->n < 64) {
        r->off[r->n] = off; r->op[r->n] = op; r->len[r->n] = len;
    }
    r->n++;
}

int main(void)
{
    static uint32_t dw[4096];
    struct rec r = {{0}, {0}, {0}, 0};
    struct gpud_walk w;
    char text[512];
    uint32_t words;

    /* 0x03ff002c is opcode 44 with length 1023: the pad, one command. */
    assert((0x03ff002cu & 0xff) == GPUD_CCMD_END_TRANSFERS && (0x03ff002cu >> 16) == 1023);

    /* A whole stream: pad, draw, two transfers, a last command.  The pad's look-alike dwords are not commands. */
    words = build_pad_stream(dw, 2);
    w = gpud_stream_walk(dw, words, MAXCMD, rec_emit, &r);
    assert(w.verdict == GPUD_WALK_EXACT && w.end == words);
    assert(w.cmds == 5 && w.transfers == 2 && r.n == 5);
    assert(r.off[0] == 0 && r.op[0] == 44 && r.len[0] == 1023);
    assert(r.off[1] == 1024 && r.op[1] == 8 && r.len[1] == 2);
    assert(r.off[2] == 1027 && r.op[2] == 43 && r.len[2] == 13);
    assert(r.off[3] == 1041 && r.op[3] == 43);

    /* The same stream cut inside the pad (a mis-split): the walk stops AT the pad header and says overrun. */
    w = gpud_stream_walk(dw, 700, MAXCMD, NULL, NULL);
    assert(w.verdict == GPUD_WALK_OVERRUN && w.end == 0 && w.bad_hdr == 0x03ff002cu && w.cmds == 0);

    /* Cut inside a transfer (header kept, body short): overrun at the transfer. */
    w = gpud_stream_walk(dw, 1027 + 5, MAXCMD, NULL, NULL);
    assert(w.verdict == GPUD_WALK_OVERRUN && w.end == 1027 && w.cmds == 2 && w.transfers == 0);

    /* Cut exactly before a transfer, and after one: both whole. */
    w = gpud_stream_walk(dw, 1027, MAXCMD, NULL, NULL);
    assert(w.verdict == GPUD_WALK_EXACT && w.cmds == 2);
    w = gpud_stream_walk(dw, 1027 + 14, MAXCMD, NULL, NULL);
    assert(w.verdict == GPUD_WALK_EXACT && w.cmds == 3 && w.transfers == 1);

    /* A header that is not a command. */
    dw[0] = 0x0000ff00u | 200u;
    w = gpud_stream_walk(dw, words, MAXCMD, NULL, NULL);
    assert(w.verdict == GPUD_WALK_BAD_OPCODE && w.end == 0);

    /* Text: bounded, informative, and never past the buffer. */
    words = build_pad_stream(dw, 20);
    assert(gpud_walk_text(text, sizeof(text), dw, words, MAXCMD) < sizeof(text));
    assert(strstr(text, "verdict=exact") && strstr(text, "0:op44/len1023") && strstr(text, "(+") && strstr(text, "last="));
    assert(gpud_walk_text(text, sizeof(text), dw, 700, MAXCMD) < sizeof(text));
    assert(strstr(text, "verdict=overrun") && strstr(text, "stop@0 hdr=0x3ff002c"));
    {
        char tiny[24];
        size_t n = gpud_walk_text(tiny, sizeof(tiny), dw, words, MAXCMD);

        assert(n < sizeof(tiny) && strlen(tiny) == n);
    }
    assert(gpud_dwords_text(text, sizeof(text), dw, 1) == 10 && !strcmp(text, "0x03ff002c"));
    {
        char big[GPUD_DIAG_DWORDS * 11 + 8];
        size_t n = gpud_dwords_text(big, sizeof(big), dw, 2000);
        unsigned spaces = 0;

        for (size_t i = 0; i < n; i++)
            spaces += big[i] == ' ';
        assert(spaces == GPUD_DIAG_DWORDS - 1u);                   /* exactly 32 dwords */
        assert(gpud_dwords_text(big, 5, dw, 2000) < 5);
    }

    /* vrend's last words: the newest three, oldest first, newlines dropped, long ones cut. */
    {
        struct gpud_msgs m;
        char longmsg[400];

        gpud_msgs_clear(&m);
        gpud_msgs_text(text, sizeof(text), &m);
        assert(!strcmp(text, "(none)"));
        gpud_msgs_add(&m, "one\n");
        gpud_msgs_add(&m, "two\n");
        gpud_msgs_add(&m, "context error reported 48 \"x\" Illegal resource 7\n");
        gpud_msgs_add(&m, "context 48 failed to dispatch TRANSFER3D: 22\n");
        gpud_msgs_text(text, sizeof(text), &m);
        assert(!strstr(text, "one") && strstr(text, "two | context error reported") && strstr(text, "dispatch TRANSFER3D: 22") && !strchr(text, '\n'));
        memset(longmsg, 'x', sizeof(longmsg) - 1);
        longmsg[sizeof(longmsg) - 1] = '\0';
        gpud_msgs_add(&m, longmsg);
        assert(strlen(m.m[(m.n - 1) % GPUD_DIAG_MSGS]) == GPUD_DIAG_MSG - 1u);
        assert(gpud_msgs_text(text, 10, &m) < 10);
    }

    /* The earlier batches (the split the core used), newest first, at most four. */
    {
        struct gpud_submit_hist h;
        char s[160];

        memset(&h, 0, sizeof(h));
        gpud_hist_text(s, sizeof(s), &h);
        assert(!strcmp(s, "(none)"));
        gpud_hist_push(&h, 1100, 0x03ff002c, 0);
        gpud_hist_push(&h, 14, 0x000d002b, 0);
        gpud_hist_push(&h, 900, 0x0003002c, 0);
        gpud_hist_push(&h, 14, 0x000d002b, 0);
        gpud_hist_push(&h, 2155, 0x03ff002c, 22);
        gpud_hist_text(s, sizeof(s), &h);
        assert(!strncmp(s, "2155/0x3ff002c/22 14/0xd002b/0 900/0x3002c/0 14/0xd002b/0", 40) && !strstr(s, "1100"));
    }
    return 0;
}
