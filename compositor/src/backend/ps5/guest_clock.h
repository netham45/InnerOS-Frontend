/* PS5 host CLOCK_MONOTONIC timestamps exposed to the Linux guest. */
#ifndef PS5WL_GUEST_CLOCK_H
#define PS5WL_GUEST_CLOCK_H
#include <stdint.h>
#include <time.h>

/* Zero outside a guest session; set exactly once from LKL_SNAP_CORE after BOOT. */
void ps5_guest_clock_set_origin(uint64_t origin_ns);
uint64_t ps5_guest_clock_from_host_ns(uint64_t host_ns);
void ps5_guest_clock_from_host_timespec(struct timespec *host_stamp);

#endif
