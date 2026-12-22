#include "guest_clock.h"
#include <stdatomic.h>

static atomic_uint_fast64_t guest_origin_ns;
static atomic_uint_fast64_t measured_origin_ns;

void ps5_guest_clock_set_origin(uint64_t origin_ns) {
	atomic_store_explicit(&guest_origin_ns, origin_ns, memory_order_release);
	atomic_store_explicit(&measured_origin_ns, 0, memory_order_release);
}

uint64_t ps5_guest_clock_measured_ns(uint64_t host_ns) {
	const uint64_t origin_ns = atomic_load_explicit(&measured_origin_ns, memory_order_acquire);
	return origin_ns && host_ns > origin_ns ? host_ns - origin_ns : 0;
}

uint64_t ps5_guest_clock_origin(void) {
	return atomic_load_explicit(&guest_origin_ns, memory_order_acquire);
}

bool ps5_guest_clock_sync(uint64_t host_before_ns, uint64_t guest_ns, uint64_t host_after_ns) {
	if (!guest_ns || host_after_ns - host_before_ns > PS5_GUEST_CLOCK_SAMPLE_MAX_NS)
		return false;
	const uint64_t origin_ns = host_before_ns + (host_after_ns - host_before_ns) / 2 - guest_ns;
	atomic_store_explicit(&guest_origin_ns, origin_ns, memory_order_release);
	atomic_store_explicit(&measured_origin_ns, origin_ns, memory_order_release);
	return true;
}

uint64_t ps5_guest_clock_vblank_ns(uint64_t host_ns) {
	const uint64_t origin_ns = ps5_guest_clock_origin();
	if (!origin_ns || host_ns <= origin_ns + PS5_GUEST_VBLANK_LEAD_NS)
		return 0;
	return host_ns - origin_ns - PS5_GUEST_VBLANK_LEAD_NS;
}

uint64_t ps5_guest_clock_from_host_ns(uint64_t host_ns) {
	uint64_t origin_ns = atomic_load_explicit(&guest_origin_ns, memory_order_acquire);
	if (!origin_ns)
		return host_ns; /* standalone PS5 compositor: no Linux guest */
	return host_ns > origin_ns ? host_ns - origin_ns : 0;
}

void ps5_guest_clock_from_host_timespec(struct timespec *host_stamp) {
	uint64_t host_ns = (uint64_t)host_stamp->tv_sec * 1000000000ull +
		(uint64_t)host_stamp->tv_nsec;
	uint64_t guest_ns = ps5_guest_clock_from_host_ns(host_ns);
	host_stamp->tv_sec = (time_t)(guest_ns / 1000000000ull);
	host_stamp->tv_nsec = (long)(guest_ns % 1000000000ull);
}
