/* PS5 host CLOCK_MONOTONIC timestamps exposed to the Linux guest. */
#ifndef PS5WL_GUEST_CLOCK_H
#define PS5WL_GUEST_CLOCK_H
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

/* A guest clock reading is used only when our two readings around it are this close. */
#define PS5_GUEST_CLOCK_SAMPLE_MAX_NS 500000ull

/* The guest's vblank grid runs this far ahead of the console's refresh. The guest compositor commits its frame a deadline margin before
 * its own vblank; this process then needs up to 2.2 ms (p99 on pf255, nothing queued on the GPU) to its VideoOut flip submit, and
 * VideoOut takes a submit until about 0.1 ms before the refresh. With no lead a phase-locked guest commits too late for the refresh it
 * targets. */
#define PS5_GUEST_VBLANK_LEAD_NS 3000000ull

/* The host CLOCK_MONOTONIC instant at which the guest's CLOCK_MONOTONIC read 0; zero outside a guest session and until measured. */
void ps5_guest_clock_set_origin(uint64_t origin_ns);
uint64_t ps5_guest_clock_origin(void);
/* The core's reading of the guest clock (LKL_CTL_STATE), bracketed by two of ours: measures the origin on this process's clock. The core's
 * own origin is on the core's clock, seconds apart from ours on the PS5, and the guest clock drifts from both: repeat about once a second.
 * false (nothing changed) when there is no guest reading or the bracket is too wide. */
bool ps5_guest_clock_sync(uint64_t host_before_ns, uint64_t guest_ns, uint64_t host_after_ns);
/* The guest's CLOCK_MONOTONIC at this host instant, or 0 unless ps5_guest_clock_sync measured the origin on our clock (the core's
 * own origin, the only one an older core gives, is seconds off). */
uint64_t ps5_guest_clock_measured_ns(uint64_t host_ns);
uint64_t ps5_guest_clock_from_host_ns(uint64_t host_ns);
void ps5_guest_clock_from_host_timespec(struct timespec *host_stamp);
/* The guest-clock instant of the guest vblank that stands for the console refresh at host_ns, or 0 while the origin is unknown: a stamp
 * on the wrong clock lies in the guest's future, where its display driver ignores it. */
uint64_t ps5_guest_clock_vblank_ns(uint64_t host_ns);

#endif
