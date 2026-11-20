#include "../src/backend/ps5/safety_phase.h"

#include <assert.h>
#include <stdio.h>

int main(void) {
    const long now = 1000;
    /* A session's synchronous audio/attach/donate/boot path is bounded even
     * with no validation timer, and may not extend a configured timer. */
    assert(ps5wl_safety_phase_until(now, 60000, 0) == 61000);
    assert(ps5wl_safety_phase_until(now, 60000, 91000) == 61000);
    assert(ps5wl_safety_phase_until(now, 60000, 35000) == 35000);
    assert(ps5wl_safety_phase_until(now, 60000, now) == now);
    puts("PASS bounded session phase cannot outlive validation deadline");
    return 0;
}
