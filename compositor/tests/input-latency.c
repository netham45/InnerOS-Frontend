/* src/backend/ps5/input_latency.h (production code): the per-stage histogram the input thread and the compositor loop both add to. */
#include "../src/backend/ps5/input_latency.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>

static void test_buckets(void) {
	assert(ps5_input_lat_bucket(0) == 0);
	assert(ps5_input_lat_bucket(1) == 1);
	assert(ps5_input_lat_bucket(2) == 2 && ps5_input_lat_bucket(3) == 2);
	assert(ps5_input_lat_bucket(4) == 3 && ps5_input_lat_bucket(7) == 3);
	assert(ps5_input_lat_bucket(1000) == 10);                 /* [512, 1024) us */
	assert(ps5_input_lat_bucket(1u << 21) == 22);
	assert(ps5_input_lat_bucket(~0ull) == PS5_INPUT_LAT_BUCKETS - 1);
	puts("latency: log2 buckets");
}

static void test_summary(void) {
	struct ps5_input_lat lat = {0};
	struct ps5_input_lat_summary s = ps5_input_lat_take(&lat);
	assert(s.count == 0 && s.max_us == 0 && s.p99_us == 0);
	/* 98 fast samples (20 us), one 3 ms, one 80 ms: the p99 sees the 3 ms, the max the 80 ms */
	for (int i = 0; i < 98; i++) ps5_input_lat_add(&lat, 20000);
	ps5_input_lat_add(&lat, 3000000);
	ps5_input_lat_add(&lat, 80000000);
	s = ps5_input_lat_take(&lat);
	assert(s.count == 100 && s.max_us == 80000);
	assert(s.mean_us == (98 * 20 + 3000 + 80000) / 100);
	assert(s.p50_us == 32);                                    /* bucket [16, 32) us */
	assert(s.p99_us == 4096);                                  /* bucket [2048, 4096) us holds the 3 ms sample */
	/* the window was cleared by take */
	s = ps5_input_lat_take(&lat);
	assert(s.count == 0 && s.max_us == 0);
	/* a window of sub-microsecond samples */
	for (int i = 0; i < 10; i++) ps5_input_lat_add(&lat, 400);
	s = ps5_input_lat_take(&lat);
	assert(s.count == 10 && s.max_us == 0 && s.p50_us <= 1 && s.p99_us <= 1);
	/* a single sample: the quantiles never exceed the max */
	ps5_input_lat_add(&lat, 5000000);
	s = ps5_input_lat_take(&lat);
	assert(s.count == 1 && s.max_us == 5000 && s.p99_us == 5000 && s.p50_us == 5000);
	puts("latency: p50 / p99 / max / mean of a window, cleared by take");
}

static struct ps5_input_lat shared;
static void *adder(void *arg) {
	(void)arg;
	for (int i = 0; i < 100000; i++) ps5_input_lat_add(&shared, (uint64_t)(i % 5000) * 1000);
	return NULL;
}
static void test_threads(void) {
	pthread_t t[4];
	for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, adder, NULL);
	for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
	struct ps5_input_lat_summary s = ps5_input_lat_take(&shared);
	assert(s.count == 400000 && s.max_us == 4999);
	puts("latency: four threads adding concurrently lose nothing");
}

int main(void) {
	test_buckets();
	test_summary();
	test_threads();
	puts("INPUT_LATENCY PASS");
	return 0;
}
