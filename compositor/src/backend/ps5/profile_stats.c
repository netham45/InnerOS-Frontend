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

void ps5wl_late_add(struct ps5wl_late_stats *late, uint64_t period_ns, uint64_t prev_gap_ns, uint64_t gap_ns,
		uint64_t present_gap_ns, uint64_t render_wait_ns)
{
	const uint64_t on_time = period_ns + period_ns / 2;
	if (!prev_gap_ns || prev_gap_ns > on_time)
		return;
	if (gap_ns >= 100000000) {
		late->pauses++;
		return;
	}
	late->animating++;
	if (gap_ns <= on_time)
		return;
	if (present_gap_ns > on_time)
		late->guest++;
	else if (render_wait_ns > period_ns / 2)
		late->gpu++;
	else
		late->other++;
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
