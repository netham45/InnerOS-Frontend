/* The visible cursor follows the native pointer directly; the guest's MOVE_CURSOR only reveals a guest-side warp.
 *
 * Native input used to reach the screen only after a guest round trip (HID poll, core worker, virtio tablet, Xorg, a blocking atomic
 * cursor commit, the cursor queue, the core worker again, a virtual pointer): ~30-45 ms idle, +80 ms under a GL load.  The
 * compositor now moves the visible cursor to the position it just sent to the guest and remembers it here.  When the guest's own
 * cursor position comes back it is
 *   - an echo of something we sent (within a few pixels of a recent position): ignored, the cursor is already there (a stale echo
 *     must never pull it back), or
 *   - anything else: the guest moved the pointer itself (an application warp, a restored session): the cursor and the logical
 *     pointer follow it.
 * Pure and header-only so compositor/tests/guest-cursor-follow.c runs the production logic. */
#ifndef PS5WL_GUEST_CURSOR_FOLLOW_H
#define PS5WL_GUEST_CURSOR_FOLLOW_H

#include <stdbool.h>
#include <stdint.h>

#define PS5WL_CURSOR_FOLLOW_RING 128u          /* recent native positions kept */
#define PS5WL_CURSOR_FOLLOW_TTL_MS 1500u       /* an echo older than this is not an echo (the guest answers in < 300 ms even under load) */
#define PS5WL_CURSOR_FOLLOW_TOLERANCE 2.5      /* px: tablet scaling + the guest's integer cursor position */

struct ps5wl_cursor_follow {
    struct { double x, y; uint64_t ms; } ring[PS5WL_CURSOR_FOLLOW_RING];
    unsigned head, count;
};

static inline void ps5wl_cursor_follow_reset(struct ps5wl_cursor_follow *f)
{
    f->head = f->count = 0;
}

/* A native sample was just routed to the guest and the visible cursor placed at (x, y) (layout px). */
static inline void ps5wl_cursor_follow_sent(struct ps5wl_cursor_follow *f, double x, double y, uint64_t now_ms)
{
    f->ring[f->head].x = x;
    f->ring[f->head].y = y;
    f->ring[f->head].ms = now_ms;
    f->head = (f->head + 1) % PS5WL_CURSOR_FOLLOW_RING;
    if (f->count < PS5WL_CURSOR_FOLLOW_RING) f->count++;
}

/* The guest reports its cursor at (x, y).  true: the guest moved the pointer itself (follow it, the history is void);
 * false: an echo of a position we sent (drop it and every older one: the guest reports in order). */
static inline bool ps5wl_cursor_follow_guest_moved(struct ps5wl_cursor_follow *f, double x, double y, uint64_t now_ms)
{
    for (unsigned i = 0; i < f->count; i++) {
        const unsigned at = (f->head + PS5WL_CURSOR_FOLLOW_RING - 1 - i) % PS5WL_CURSOR_FOLLOW_RING;   /* newest first */
        const double dx = f->ring[at].x - x, dy = f->ring[at].y - y;
        if (now_ms - f->ring[at].ms > PS5WL_CURSOR_FOLLOW_TTL_MS) break;
        if (dx <= PS5WL_CURSOR_FOLLOW_TOLERANCE && dx >= -PS5WL_CURSOR_FOLLOW_TOLERANCE &&
            dy <= PS5WL_CURSOR_FOLLOW_TOLERANCE && dy >= -PS5WL_CURSOR_FOLLOW_TOLERANCE) {
            f->count = i;                  /* keep only the positions sent after the one echoed */
            return false;
        }
    }
    ps5wl_cursor_follow_reset(f);
    return true;
}

#endif
