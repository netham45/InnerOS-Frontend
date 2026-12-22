#include <assert.h>
#include <stdint.h>
#include <time.h>
#include "../src/backend/ps5/guest_clock.h"

int main(void) {
	const uint64_t origin = 4653000000000ull;
	struct timespec stamp = { .tv_sec = 4654, .tv_nsec = 345678901 };
	ps5_guest_clock_set_origin(0);
	assert(ps5_guest_clock_from_host_ns(origin + 1234567890ull) == origin + 1234567890ull);
	ps5_guest_clock_set_origin(origin);
	assert(ps5_guest_clock_from_host_ns(origin - 1) == 0);
	assert(ps5_guest_clock_from_host_ns(origin) == 0);
	assert(ps5_guest_clock_from_host_ns(origin + 1234567890ull) == 1234567890ull);
	ps5_guest_clock_from_host_timespec(&stamp);
	assert(stamp.tv_sec == 1 && stamp.tv_nsec == 345678901);
	ps5_guest_clock_set_origin(origin + 1000000000ull); /* a later BOOT */
	assert(ps5_guest_clock_from_host_ns(origin + 1234567890ull) == 234567890ull);
	ps5_guest_clock_set_origin(0);
	assert(ps5_guest_clock_from_host_ns(1000000) == 1000000);

	/* The core's clock is seconds away from ours: only the bracketed guest reading gives the origin, and it follows drift. */
	const uint64_t host = 9000000000000ull, guest = 250000000000ull;
	assert(ps5_guest_clock_vblank_ns(host) == 0); /* unmeasured: nothing may be published */
	ps5_guest_clock_set_origin(origin);          /* an older core's own origin is not on our clock: GPU timestamps stay untranslated */
	assert(ps5_guest_clock_measured_ns(host) == 0);
	ps5_guest_clock_set_origin(0);
	assert(!ps5_guest_clock_sync(host, 0, host + 20000));
	assert(!ps5_guest_clock_sync(host, guest, host + PS5_GUEST_CLOCK_SAMPLE_MAX_NS + 1));
	assert(ps5_guest_clock_origin() == 0);
	assert(ps5_guest_clock_sync(host, guest, host + 20000));
	assert(ps5_guest_clock_from_host_ns(host + 10000) == guest);
	assert(ps5_guest_clock_vblank_ns(host + 10000) == guest - PS5_GUEST_VBLANK_LEAD_NS);
	assert(ps5_guest_clock_sync(host + 1000000000ull, guest + 1000018000ull, host + 1000020000ull));
	assert(ps5_guest_clock_from_host_ns(host + 1000010000ull) == guest + 1000018000ull);
	assert(ps5_guest_clock_measured_ns(host + 1000010000ull) == guest + 1000018000ull);
	ps5_guest_clock_set_origin(0);
	assert(ps5_guest_clock_measured_ns(host + 1000010000ull) == 0);
	return 0;
}
