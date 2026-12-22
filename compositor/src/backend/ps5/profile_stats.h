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
/* Every new frame that follows on-time ones (an animation), by where a late one lost its refresh.  A frame is late when it reaches the
 * screen more than 1.5 refreshes after the one before; after 100 ms it is a pause in the animation instead. */
struct ps5wl_late_stats {
	uint64_t animating;     /* frames that followed an on-time one, late or not */
	uint64_t guest;         /* late: the guest's present came a refresh or more after the previous one */
	uint64_t gpu;           /* late: the guest was on time, our render waited more than half a refresh */
	uint64_t other;         /* late with both on time: the flip itself, or this process */
	uint64_t pauses;
};
/* prev_gap_ns: screen time of the frame before the previous one (0: none); gap_ns: of the previous one.  present_gap_ns: between the two
 * frames' guest presents.  render_wait_ns: commit to render done (0: no render to wait for). */
void ps5wl_late_add(struct ps5wl_late_stats *late, uint64_t period_ns, uint64_t prev_gap_ns, uint64_t gap_ns,
		uint64_t present_gap_ns, uint64_t render_wait_ns);
void ps5wl_profile_add(struct ps5wl_profile_stats *stats, uint64_t duration_ns);
struct ps5wl_profile_summary ps5wl_profile_summarize(const struct ps5wl_profile_stats *stats);

#endif
