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
	return 0;
}
