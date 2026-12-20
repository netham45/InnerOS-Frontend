/* Per-stage input latency, always on and bounded (no allocation, relaxed atomics: the input thread and the compositor loop both add).
 *
 * One input event crosses these stages; each has its own histogram so a lagging input names the stage that grew:
 *   WAKE   the input thread's wake after its sleep, late against the deadline it set (CPU starvation / priority of the thread)
 *   SDK    sceKeyboardReadState + sceMouseRead + scePadReadState of one poll (a blocking Sony call)
 *   LANE   the guest hand-off of one poll: HID diff + every virtio-input post to the core (the ctl calls)
 *   POST   one post to the core (the syscall into the core: queue, lock, interrupt raise)
 *   MAIN   the compositor-bound residue of a poll, from sampling to the compositor loop applying it (a stalled main loop)
 * The core side of the same event (post -> guest interrupt handled) is the core's `irq.ack.input` latency site (`ps5: mw irq.ack.input`).
 * Log2 microsecond buckets: bucket b holds [2^(b-1), 2^b) us (bucket 0: < 1 us), the last one everything above.  Pure and header-only so
 * compositor/tests/input-latency.c runs the production code. */
#ifndef PS5WL_INPUT_LATENCY_H
#define PS5WL_INPUT_LATENCY_H

#include <stdatomic.h>
#include <stdint.h>

#define PS5_INPUT_LAT_BUCKETS 24u     /* last bucket: >= 2^22 us (4.2 s) */

enum ps5_input_stage {
	PS5_INPUT_STAGE_WAKE,
	PS5_INPUT_STAGE_SDK,
	PS5_INPUT_STAGE_LANE,
	PS5_INPUT_STAGE_POST,
	PS5_INPUT_STAGE_MAIN,
	PS5_INPUT_STAGES,
};

struct ps5_input_lat {
	atomic_uint bucket[PS5_INPUT_LAT_BUCKETS];
	atomic_ullong count, sum_us, max_us;
};

struct ps5_input_lat_summary {
	uint64_t count, mean_us, p50_us, p99_us, max_us;   /* p50 / p99: upper bound of the bucket holding the quantile */
};

static inline unsigned ps5_input_lat_bucket(uint64_t us)
{
	unsigned b = 0;
	while (us != 0 && b < PS5_INPUT_LAT_BUCKETS - 1) {
		us >>= 1;
		b++;
	}
	return b;
}

static inline void ps5_input_lat_add(struct ps5_input_lat *lat, uint64_t ns)
{
	const uint64_t us = ns / 1000u;
	unsigned long long seen;

	atomic_fetch_add_explicit(&lat->bucket[ps5_input_lat_bucket(us)], 1u, memory_order_relaxed);
	atomic_fetch_add_explicit(&lat->count, 1u, memory_order_relaxed);
	atomic_fetch_add_explicit(&lat->sum_us, us, memory_order_relaxed);
	seen = atomic_load_explicit(&lat->max_us, memory_order_relaxed);
	while (us > seen && !atomic_compare_exchange_weak_explicit(&lat->max_us, &seen, us,
			memory_order_relaxed, memory_order_relaxed)) {}
}

static inline uint64_t ps5_input_lat_bucket_top_us(unsigned b)
{
	return b == 0 ? 1 : (uint64_t)1 << b;
}

/* Reads and clears the window (each field exchanged on its own: a sample landing in between is counted in this window or the next). */
static inline struct ps5_input_lat_summary ps5_input_lat_take(struct ps5_input_lat *lat)
{
	struct ps5_input_lat_summary s = {0};
	uint64_t hist[PS5_INPUT_LAT_BUCKETS], total = 0, sum;
	uint64_t seen = 0, p50, p99;
	int p50_set = 0, p99_set = 0;

	for (unsigned b = 0; b < PS5_INPUT_LAT_BUCKETS; b++) {
		hist[b] = atomic_exchange_explicit(&lat->bucket[b], 0u, memory_order_relaxed);
		total += hist[b];
	}
	atomic_exchange_explicit(&lat->count, 0u, memory_order_relaxed);
	sum = atomic_exchange_explicit(&lat->sum_us, 0u, memory_order_relaxed);
	s.max_us = atomic_exchange_explicit(&lat->max_us, 0u, memory_order_relaxed);
	s.count = total;
	if (total == 0)
		return s;
	s.mean_us = sum / total;
	p50 = (total + 1) / 2;
	p99 = (total * 99 + 99) / 100;
	for (unsigned b = 0; b < PS5_INPUT_LAT_BUCKETS; b++) {
		seen += hist[b];
		if (!p50_set && seen >= p50) {
			s.p50_us = ps5_input_lat_bucket_top_us(b);
			p50_set = 1;
		}
		if (!p99_set && seen >= p99) {
			s.p99_us = ps5_input_lat_bucket_top_us(b);
			p99_set = 1;
		}
	}
	if (s.p99_us > s.max_us && s.max_us != 0)
		s.p99_us = s.max_us;            /* the bucket's top over-reports a window whose largest sample is below it */
	if (s.p50_us > s.p99_us)
		s.p50_us = s.p99_us;
	return s;
}

#endif
