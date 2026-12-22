#include "../src/backend/ps5/profile_stats.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
	struct ps5wl_profile_stats stats = {0};
	struct ps5wl_profile_summary empty = ps5wl_profile_summarize(&stats);
	assert(empty.count == 0 && empty.p50_us == 0 && empty.p99_us == 0);
	for (int i = 0; i < 98; ++i)
		ps5wl_profile_add(&stats, 500000); /* bucket zero must stay at zero */
	ps5wl_profile_add(&stats, 21000000);
	ps5wl_profile_add(&stats, 790000000);
	struct ps5wl_profile_summary result = ps5wl_profile_summarize(&stats);
	assert(result.count == 100 && result.mean_us == 8600 && result.p50_us == 0);
	assert(result.p99_us == 21000 && result.max_us == 790000 && result.over_20ms == 2);
	memset(&stats, 0, sizeof(stats));
	ps5wl_profile_add(&stats, 16666666);
	ps5wl_profile_add(&stats, 17000000);
	result = ps5wl_profile_summarize(&stats);
	assert(result.count == 2 && result.mean_us == 16833);
	assert(result.p50_us == 16000 && result.p99_us == 17000 && result.max_us == 17000);

	const uint64_t P = 16683350;
	struct ps5wl_late_stats late = {0};
	ps5wl_late_add(&late, P, 0, 2 * P, 2 * P, 0);        /* no animation yet */
	ps5wl_late_add(&late, P, 30 * P, 2 * P, 2 * P, 0);   /* nor after a gap */
	assert(late.animating == 0);
	ps5wl_late_add(&late, P, P, P, P, P / 4);
	ps5wl_late_add(&late, P, P, 2 * P, 2 * P, 15000000); /* a late guest frame is the guest's, whatever else waited */
	ps5wl_late_add(&late, P, P, 2 * P, P, 15000000);     /* on-time present, the render waited for the GPU */
	ps5wl_late_add(&late, P, P, 2 * P, P, 600000);
	ps5wl_late_add(&late, P, P, 200000000, 200000000, 0);
	assert(late.animating == 4 && late.guest == 1 && late.gpu == 1 && late.other == 1 && late.pauses == 1);
	puts("ps5-profile-stats: PASS");
	return 0;
}
