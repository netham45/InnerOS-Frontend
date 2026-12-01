/* Run with: cc -std=c11 -Wall -Wextra -Werror tests/gpud-submit-trace.c -o /tmp/gpud-submit-trace && /tmp/gpud-submit-trace */
#include "../gpu-server/vtest/gpud_submit_trace.h"
#include <assert.h>
#include <stdio.h>

static struct gst_local local;
static struct gst_window win;

int main(void)
{
    gst_begin(&local, 3, 8, 24, 401, 1000);
    gst_ccmd(&local, 8, "DRAW", 17, 1001, 1310);
    gst_ccmd(&local, 8, "DRAW", 22, 1310, 1340);
    gst_native(&local, 1, "vkWaitSemaphores", 0, 1010, 1310);
    gst_ccmd(&local, 280, "glFinish", 0, 1040, 1300);
    gst_ccmd(&local, 288, "invalid", 0, 1000, 1400);
    gst_ccmd(&local, 7, "clock reversed", 0, 1050, 1030);
    gst_merge(&win, &local, "kwin_wayland", 1400);
    assert(win.batches == 1);
    assert(win.rows[8].count == 2 && win.rows[8].ticks == 339 && win.rows[8].max == 309);
    assert(!win.rows[7].count && win.rows[257].ticks == 300 && win.rows[280].ticks == 260);
    assert(win.top[0].ctx == 3 && win.top[0].wire_ctx == 8 && win.top[0].op == 24 && win.top[0].words == 401);
    assert(!strcmp(win.top[0].context, "kwin_wayland") && win.top[0].ticks == 400);
    assert(win.top[0].ccmd[0].arg == 17 && win.top[0].ccmd[1].arg == 22);
    assert(win.top[0].native[0].id == 1 && win.top[0].native[1].id == 24);

    for (unsigned i = 1; i <= 11; i++) {
        gst_begin(&local, i, 0, 24, 50, 2000);
        for (unsigned j = 0; j < 7; j++)
            gst_ccmd(&local, 9, "BLIT", j, 2050, 2050 + j);
        gst_merge(&win, &local, "long-name-that-is-truncated", 2000 + i * 100);
    }
    assert(win.batches == 12 && win.rows[8].count == 2 && win.rows[9].count == 77 && win.rows[9].max == 6);
    for (unsigned i = 0; i < GST_TOP_BATCHES; i++) {
        const struct gst_batch *b = &win.top[i];
        assert(b->ctx == 11 - i && b->ticks == (11 - i) * 100);
        assert(!strcmp(b->context, "long-name-that-") && !b->native[0].ticks);
        for (unsigned j = 0; j < GST_TOP_SPANS; j++)
            assert(b->ccmd[j].ticks == 6 - j);
    }
    puts("gpud submit trace accounting: PASS");
    return 0;
}
