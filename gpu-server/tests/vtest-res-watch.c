/* Unit test of vtest/gpud_res_watch.h: the events of a watched texture in a guest's command stream, and the bucket of the `gpud res watch` lines.
 * cc -std=gnu11 -Wall -Wextra -Werror -Igpu-server/vtest -o build/gpud/vtest-res-watch gpu-server/tests/vtest-res-watch.c && build/gpud/vtest-res-watch
 * Mutation (each run on kvmhost, each killed): read the surface's resource from the wrong dword, forget a destroyed view, let the bucket refill past GPUD_WATCH_BURST, drop the cap on the events of a
 * line. */
#include "gpud_res_watch.h"
#include <assert.h>
#include <string.h>

#define H(op, obj, len) ((uint32_t)(op) | ((uint32_t)(obj) << 8) | ((uint32_t)(len) << 16))
#define MAXCMD 64u
#define WATCHED 100u
#define OTHER 300u

static bool is_watched(void *ctx, uint32_t id)
{
    (void)ctx;
    return id == WATCHED;
}

static uint32_t put(uint32_t *dw, uint32_t n, const uint32_t *cmd, uint32_t words)
{
    memcpy(dw + n, cmd, (size_t)words * 4u);
    return n + words;
}

/* a batch the way Chromium's compositor draws a video frame: a surface and a view of the texture, render into it, sample it, copy a staging buffer into it, destroy the surface */
static uint32_t frame(uint32_t *dw)
{
    uint32_t n = 0;
    const uint32_t surface[] = { H(1, 8, 5), 7, WATCHED, 8, 0, 0 };
    const uint32_t view[] = { H(1, 6, 6), 9, WATCHED, 8, 0, 0, 0x688 };
    const uint32_t other_view[] = { H(1, 6, 6), 11, OTHER, 8, 0, 0, 0x688 };
    const uint32_t fb[] = { H(5, 0, 3), 1, 0, 7 };
    uint32_t clear[9] = { H(7, 0, 8), 0x4, 0, 0, 0, 0x3f800000u, 0, 0, 0 };
    uint32_t draw[13] = { H(8, 0, 12) };
    const uint32_t views[] = { H(10, 0, 3), 4, 0, 9 };
    uint32_t xfer[15] = { H(45, 0, 14), WATCHED, 0, 0, 1792, 0, 0, 0, 0, 426, 320, 1, 200, 0, 1 };
    const uint32_t destroy[] = { H(3, 8, 1), 7 };

    n = put(dw, n, surface, 6);
    n = put(dw, n, view, 7);
    n = put(dw, n, other_view, 7);
    n = put(dw, n, fb, 4);
    n = put(dw, n, clear, 9);
    n = put(dw, n, draw, 13);
    n = put(dw, n, draw, 13);
    n = put(dw, n, views, 4);
    n = put(dw, n, xfer, 15);
    n = put(dw, n, destroy, 2);
    return n;
}

static void events(void)
{
    uint32_t dw[256], words;
    struct gpud_watch w;
    char text[960];

    memset(&w, 0, sizeof(w));
    words = frame(dw);
    assert(gpud_watch_scan_batch(&w, is_watched, NULL, dw, words, MAXCMD, text, sizeof(text)) == 8u);
    /* in stream order, each at its place */
    {
        const char *at = text;
        const char *const order[] = { "mk-surface h=7 res=100 fmt=8 lvl=0", "mk-view h=9 res=100 fmt=8", "fb=100", "clear>100 buffers=0x4 rgba=0,0,0,1", "draw>100 x2",
                                      "sample h=9 res=100 stage=4 slot=0", "copy-xfer dst=100 to-host src=200 box=0,0,0+426x320x1", "rm-surface h=7 res=100" };
        unsigned i;

        for (i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
            at = strstr(at, order[i]);
            assert(at != NULL);
            at += strlen(order[i]);
        }
    }
    assert(strstr(text, "res=300") == NULL);     /* the view of another texture is not followed */
    assert(w.fb_res == WATCHED);                 /* the framebuffer still renders into it: the next batch's draws are counted against it */
    assert(gpud_watch_find(&w, 7, GPUD_OBJ_SURFACE) == NULL);    /* destroyed */
    assert(gpud_watch_find(&w, 9, GPUD_OBJ_SAMPLER_VIEW) != NULL);

    /* the next batch: a view made earlier is known, a draw into the framebuffer set earlier is a line of its own, and another framebuffer ends it */
    {
        uint32_t dw2[64], n = 0;
        const uint32_t draw[13] = { H(8, 0, 12) };
        const uint32_t views[] = { H(10, 0, 3), 4, 1, 9 };
        const uint32_t fb_off[] = { H(5, 0, 3), 1, 0, 55 };

        n = put(dw2, n, draw, 13);
        n = put(dw2, n, views, 4);
        n = put(dw2, n, fb_off, 4);
        assert(gpud_watch_scan_batch(&w, is_watched, NULL, dw2, n, MAXCMD, text, sizeof(text)) == 3u);
        assert(strstr(text, " draw>100 x1") != NULL);
        assert(strstr(text, "sample h=9 res=100 stage=4 slot=1") != NULL);
        assert(strstr(text, "fb-off(was 100)") != NULL);
        assert(w.fb_res == 0);
    }
}

static void quiet(void)
{
    uint32_t dw[64], n = 0;
    struct gpud_watch w;
    char text[64];
    const uint32_t surface[] = { H(1, 8, 5), 7, OTHER, 8, 0, 0 };
    const uint32_t fb[] = { H(5, 0, 3), 1, 0, 7 };
    const uint32_t draw[13] = { H(8, 0, 12) };

    memset(&w, 0, sizeof(w));
    n = put(dw, n, surface, 6);
    n = put(dw, n, fb, 4);
    n = put(dw, n, draw, 13);
    assert(gpud_watch_scan_batch(&w, is_watched, NULL, dw, n, MAXCMD, text, sizeof(text)) == 0u);
    assert(text[0] == '\0' && w.fb_res == 0);
    /* a stream cut inside a command is not read past its end */
    assert(gpud_watch_scan_batch(&w, is_watched, NULL, dw, 3, MAXCMD, text, sizeof(text)) == 0u);
}

static void capped(void)
{
    uint32_t dw[512], n = 0, i, ev;
    struct gpud_watch w;
    char text[960];
    const uint32_t surface[] = { H(1, 8, 5), 7, WATCHED, 8, 0, 0 };
    const uint32_t destroy[] = { H(3, 8, 1), 7 };

    memset(&w, 0, sizeof(w));
    for (i = 0; i < GPUD_WATCH_EVENTS + 6u; i++) {
        n = put(dw, n, surface, 6);
        n = put(dw, n, destroy, 2);
    }
    ev = gpud_watch_scan_batch(&w, is_watched, NULL, dw, n, MAXCMD, text, sizeof(text));
    assert(ev == 2u * (GPUD_WATCH_EVENTS + 6u));
    assert(strstr(text, "(+") != NULL);
    /* a short buffer is cut, never overrun */
    assert(gpud_watch_scan_batch(&w, is_watched, NULL, dw, n, MAXCMD, text, 16) == ev);
    assert(strlen(text) < 16u);
}

static void views_table(void)
{
    struct gpud_watch w;
    uint32_t i;

    memset(&w, 0, sizeof(w));
    for (i = 1; i <= GPUD_WATCH_OBJS + 4u; i++)
        gpud_watch_remember(&w, i, WATCHED, GPUD_OBJ_SAMPLER_VIEW);
    /* the oldest are replaced, the newest are known, an update of a known handle takes no slot */
    assert(gpud_watch_find(&w, GPUD_WATCH_OBJS + 4u, GPUD_OBJ_SAMPLER_VIEW) != NULL);
    assert(gpud_watch_find(&w, 1, GPUD_OBJ_SAMPLER_VIEW) == NULL);
    assert(gpud_watch_find(&w, GPUD_WATCH_OBJS + 4u, GPUD_OBJ_SURFACE) == NULL);   /* a view handle is not a surface handle */
    gpud_watch_remember(&w, GPUD_WATCH_OBJS + 4u, OTHER, GPUD_OBJ_SAMPLER_VIEW);
    assert(gpud_watch_find(&w, GPUD_WATCH_OBJS + 4u, GPUD_OBJ_SAMPLER_VIEW)->res == OTHER);
    assert(gpud_watch_find(&w, GPUD_WATCH_OBJS + 3u, GPUD_OBJ_SAMPLER_VIEW) != NULL);
}

static void bucket(void)
{
    struct gpud_watch w;
    const uint64_t step = 1000u / GPUD_WATCH_PER_S;
    uint32_t i, printed = 0;

    memset(&w, 0, sizeof(w));
    for (i = 0; i < GPUD_WATCH_BURST + 10u; i++)
        if (gpud_watch_take(&w, 1000) != UINT32_MAX)
            printed++;
    assert(printed == GPUD_WATCH_BURST && w.skipped == 10u);
    assert(!gpud_watch_ready(&w, 1000 + step - 1u));
    assert(gpud_watch_ready(&w, 1000 + step));
    assert(gpud_watch_take(&w, 1000 + step) == 10u && w.skipped == 0u);
    assert(gpud_watch_ready(&w, 1000000) && w.tokens == GPUD_WATCH_BURST);
}

int main(void)
{
    events();
    quiet();
    capped();
    views_table();
    bucket();
    return 0;
}
