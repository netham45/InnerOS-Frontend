#ifndef PS5WL_PROFILE_STATS_H
#define PS5WL_PROFILE_STATS_H

#include <stdint.h>

/* The last bucket contains all samples >=500 ms; max remains exact. */
#define PS5WL_PROFILE_BUCKETS 501
struct ps5wl_profile_stats {
	uint32_t histogram[PS5WL_PROFILE_BUCKETS];
	uint64_t count, sum_ns, max_ns;
	uint64_t over_20ms;
};
struct ps5wl_profile_summary {
	uint64_t count, mean_us, p50_us, p99_us, max_us, over_20ms;
};
void ps5wl_profile_add(struct ps5wl_profile_stats *stats, uint64_t duration_ns);
struct ps5wl_profile_summary ps5wl_profile_summarize(const struct ps5wl_profile_stats *stats);

#endif
