#include "../src/backend/ps5/safety_phase.h"

#include <assert.h>
#include <stdio.h>

int main(void) {
    const long now = 1000;
    /* The async BOOT worker gets fifteen minutes for a cold stock desktop,
     * never extending the configured validation deadline. The event-loop
     * heartbeat watchdog is independent of this phase bound. */
    assert(ps5wl_safety_phase_until(now, 900000, 0) == 901000);
    assert(ps5wl_safety_phase_until(now, 900000, 904000) == 901000);
    assert(ps5wl_safety_phase_until(now, 900000, 35000) == 35000);
    assert(ps5wl_safety_phase_until(now, 900000, now) == now);
    assert(!ps5wl_safety_boot_abort_due(now + 179999, now, now));
    assert(ps5wl_safety_boot_abort_due(now + 180000, now, now));
    assert(!ps5wl_safety_boot_abort_due(now + 899999, now, now + 800000));
    assert(ps5wl_safety_boot_abort_due(now + 900000, now, now + 800000));
    puts("PASS BOOT halts on 180s printk silence or 900s age, whichever comes first");
    _Atomic int state = PS5WL_STARTUP_ACTIVE;
    assert(ps5wl_safety_defer_exit(&state));
    assert(atomic_load(&state) == PS5WL_STARTUP_DEFERRED);
    assert(ps5wl_safety_defer_exit(&state));
    assert(atomic_exchange(&state, PS5WL_STARTUP_IDLE) == PS5WL_STARTUP_DEFERRED);
    assert(!ps5wl_safety_defer_exit(&state));
    atomic_store(&state, PS5WL_STARTUP_ACTIVE);
    assert(atomic_exchange(&state, PS5WL_STARTUP_IDLE) == PS5WL_STARTUP_ACTIVE);
    assert(!ps5wl_safety_defer_exit(&state));
    puts("PASS startup deadline defers process exit until worker completion");
    puts("PASS cold-boot phase cannot outlive validation deadline");
    return 0;
}
