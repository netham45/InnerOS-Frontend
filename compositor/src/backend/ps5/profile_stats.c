#include "profile_stats.h"

#include <stdbool.h>
void ps5wl_profile_add(struct ps5wl_profile_stats *stats, uint64_t duration_ns)
{
	uint64_t millis = duration_ns / 1000000;
	unsigned bucket = millis >= PS5WL_PROFILE_BUCKETS ?
		PS5WL_PROFILE_BUCKETS - 1 : millis;
	stats->histogram[bucket]++;
	stats->count++;
	stats->sum_ns += duration_ns;
	if (duration_ns > stats->max_ns)
		stats->max_ns = duration_ns;
	if (duration_ns > 20000000)
		stats->over_20ms++;
}

struct ps5wl_profile_summary ps5wl_profile_summarize(const struct ps5wl_profile_stats *stats)
{
	struct ps5wl_profile_summary summary = {
		.count = stats->count,
		.mean_us = stats->count ? stats->sum_ns / stats->count / 1000 : 0,
		.max_us = stats->max_ns / 1000,
		.over_20ms = stats->over_20ms,
	};
	if (!summary.count)
		return summary;
	const uint64_t p50 = (summary.count + 1) / 2;
	const uint64_t p99 = (summary.count * 99 + 99) / 100;
	uint64_t seen = 0;
	bool p50_set = false;
	for (unsigned i = 0; i < PS5WL_PROFILE_BUCKETS; i++) {
		seen += stats->histogram[i];
		if (!p50_set && seen >= p50) {
			summary.p50_us = i * 1000;
			p50_set = true;
		}
		if (seen >= p99) {
			summary.p99_us = i * 1000;
			break;
		}
	}
	return summary;
}
