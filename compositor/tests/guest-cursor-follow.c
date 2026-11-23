/* The visible-cursor follow rule (src/guest_cursor_follow.h): echoes of what we sent never move the cursor, a guest-side warp does.
 * cc -std=c11 -Wall -Wextra -Werror -I compositor/src compositor/tests/guest-cursor-follow.c -o build/guest-cursor-follow && build/guest-cursor-follow */
#include "guest_cursor_follow.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    struct ps5wl_cursor_follow f;
    ps5wl_cursor_follow_reset(&f);
    /* nothing sent yet (session start, restored position): the guest's position is a move */
    assert(ps5wl_cursor_follow_guest_moved(&f, 100, 100, 1000));

    /* a fast drag: 40 samples sent, the guest answers late and in order */
    for (unsigned i = 0; i < 40; i++) ps5wl_cursor_follow_sent(&f, 200 + i * 10, 300 + i * 3, 2000 + i * 4);
    assert(!ps5wl_cursor_follow_guest_moved(&f, 200 + 5 * 10 + 1, 300 + 5 * 3, 2300));   /* an old position, within tolerance: echo */
    assert(f.count == 34);                                                                /* the five older ones are gone */
    assert(!ps5wl_cursor_follow_guest_moved(&f, 200 + 39 * 10, 300 + 39 * 3 - 2, 2310));  /* the newest: echo, nothing remains */
    assert(f.count == 0);
    /* an application warp (pointer lock re-centre) is not an echo */
    ps5wl_cursor_follow_sent(&f, 500, 500, 3000);
    assert(ps5wl_cursor_follow_guest_moved(&f, 960, 540, 3010));
    assert(f.count == 0);
    /* once reset, a late echo of the pre-warp positions counts as a move (it cannot be told apart) -- but only within the ring */
    ps5wl_cursor_follow_sent(&f, 10, 10, 4000);
    /* an echo older than the TTL is not an echo */
    assert(ps5wl_cursor_follow_guest_moved(&f, 10, 10, 4000 + PS5WL_CURSOR_FOLLOW_TTL_MS + 1));
    /* the ring wraps: more samples than it holds keep the newest ones */
    for (unsigned i = 0; i < 3 * PS5WL_CURSOR_FOLLOW_RING; i++) ps5wl_cursor_follow_sent(&f, i, 0, 5000 + i);
    assert(f.count == PS5WL_CURSOR_FOLLOW_RING);
    assert(!ps5wl_cursor_follow_guest_moved(&f, 3 * PS5WL_CURSOR_FOLLOW_RING - 1, 0, 5000 + 3 * PS5WL_CURSOR_FOLLOW_RING));
    assert(ps5wl_cursor_follow_guest_moved(&f, 0, 0, 5000 + 3 * PS5WL_CURSOR_FOLLOW_RING));   /* fell off the ring */
    puts("guest cursor follow: PASS");
    return 0;
}
