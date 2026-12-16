/* The deep snapshot's triggers and rate limits (src/deep_trigger.h): T1 stepping, the gate (once per 60 s per class, three per boot per class, one in
 * flight), T3 from the core's trail line, T4/T5/T6 from the sampler's lines, T7 markers. Sample lines are the shape the real sampler prints
 * (guest-sample <file> k=v ...; guest_sampler.h, exercised against fixtures by guest-sampler.sh). */
#include "../src/deep_trigger.h"

#include <stdio.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s (line %d)\n", #cond, __LINE__); failures++; } } while (0)

static void gate(void) {
	struct deep_gate g = DEEP_GATE_INIT;
	uint64_t now = 1000;
	unsigned id = deep_gate_admit(&g, DEEP_T1_GPU_STALL, now);
	CHECK(id == 1);
	CHECK(deep_gate_admit(&g, DEEP_T2_MAIN_STALL, now + 100) == 0);              /* one in flight */
	deep_gate_done(&g);
	CHECK(deep_gate_admit(&g, DEEP_T1_GPU_STALL, now + 59999) == 0);             /* same class inside 60 s */
	id = deep_gate_admit(&g, DEEP_T2_MAIN_STALL, now + 100);
	CHECK(id == 2);                                                               /* another class is free */
	deep_gate_done(&g);
	now += 60000;
	CHECK(deep_gate_admit(&g, DEEP_T1_GPU_STALL, now) == 3);                     /* 60 s later */
	deep_gate_done(&g);
	now += 60000;
	CHECK(deep_gate_admit(&g, DEEP_T1_GPU_STALL, now) == 4);                     /* third of this class */
	deep_gate_done(&g);
	now += 600000;
	CHECK(deep_gate_admit(&g, DEEP_T1_GPU_STALL, now) == 0);                     /* three per boot per class */
	CHECK(deep_gate_admit(&g, DEEP_NONE, now) == 0 && deep_gate_admit(&g, DEEP_CLASSES, now) == 0);
	deep_gate_boot(&g);
	id = deep_gate_admit(&g, DEEP_T1_GPU_STALL, now);
	CHECK(id == 5);                                                               /* a new boot starts the budgets over; ids keep counting */
	deep_gate_done(&g);
}

static void t1(void) {
	struct deep_t1 s;
	deep_t1_reset(&s);
	CHECK(!deep_t1_step(&s, 20, 100));                                            /* baseline */
	for (unsigned i = 0; i < 20; i++)
		CHECK(!deep_t1_step(&s, 20, 100));                                        /* idle: frames and requests flat, never */
	CHECK(deep_t1_step(&s, 20, 101));                                              /* 21 flat polls behind it: the first rising request fires at once */
	/* restart to test the exact edge: the fifth flat poll */
	deep_t1_reset(&s);
	CHECK(!deep_t1_step(&s, 20, 100));
	unsigned fired = 0, at = 0;
	for (unsigned i = 1; i <= 140; i++)
		if (deep_t1_step(&s, 20, 100 + i)) {
			fired++;
			if (fired == 1) at = i;
			if (fired == 2) CHECK(i == at + 60);                                 /* a stall repeats once a minute */
		}
	CHECK(at == 5 && fired == 3);                                                 /* polls 5, 65, 125 */
	CHECK(!deep_t1_step(&s, 21, 500));                                            /* a presented frame re-arms */
	for (unsigned i = 1; i <= 4; i++)
		CHECK(!deep_t1_step(&s, 21, 500 + i));
	CHECK(deep_t1_step(&s, 21, 505));
}

static void core_line(void) {
	char why[64];
	uint32_t last = 0;
	CHECK(deep_core_line("ps5: trail a: seq=9 up_ms=9000 dt_ms=1000 ovd_ms=0 deep=0/0 lg=1/2/3/4K", &last, why, sizeof(why)) == DEEP_NONE);
	CHECK(deep_core_line("[ 12.1] ps5: trail a: seq=10 up_ms=10000 dt_ms=1000 ovd_ms=31000 deep=3/1 lg=1/2/3/4K", &last, why, sizeof(why)) == DEEP_T3_CORE);
	CHECK(last == 3 && !strcmp(why, "core-deep-3-mask-1"));
	CHECK(deep_core_line("ps5: trail a: seq=11 deep=3/1 lg=1", &last, why, sizeof(why)) == DEEP_NONE);   /* the same dump */
	CHECK(deep_core_line("ps5: trail a: seq=12 deep=4/12 lg=1", &last, why, sizeof(why)) == DEEP_T3_CORE && !strcmp(why, "core-deep-4-mask-12"));
	CHECK(deep_core_line("ps5: trail b: kth=1 deep=9/1", &last, why, sizeof(why)) == DEEP_NONE);        /* only line a */
	CHECK(deep_core_line("ps5: trail a: seq=1 nodeep", &last, why, sizeof(why)) == DEEP_NONE);
}

static void markers(void) {
	char why[64];
	CHECK(deep_marker_line("kwin_wayland: main thread was hanging", why, sizeof(why)) == DEEP_T7_MARKER && !strcmp(why, "marker-main-thread-hanging"));
	CHECK(deep_marker_line("Key repeat discarded, Wayland compositor doesn't reply", why, sizeof(why)) == DEEP_T7_MARKER);
	CHECK(deep_marker_line("Out of memory: Killed process 123 (steam)", why, sizeof(why)) == DEEP_T7_MARKER && !strcmp(why, "marker-oom-kill"));
	CHECK(deep_marker_line("ordinary line", why, sizeof(why)) == DEEP_NONE);
}

static unsigned feed(struct deep_sample *s, const char *line) {
	char why[64];
	return deep_sample_line(s, line, why, sizeof(why));
}

static void samples(void) {
	struct deep_sample s;
	memset(&s, 0, sizeof(s));
	char why[64];
	CHECK(feed(&s, "guest-console: guest-sample /proc/loadavg 0.1=0.2=0.3") == DEEP_NONE);
	CHECK(feed(&s, "guest-sample /proc/pressure/memory some=avg10=3.00=avg60=1.00 full=avg10=0.50=avg60=0.20") == DEEP_NONE);
	CHECK(deep_sample_line(&s, "guest-process: guest-sample /proc/pressure/memory some=avg10=3.00 full=avg10=1.25=avg60=0.20", why, sizeof(why)) == DEEP_T4_RECLAIM);
	CHECK(!strcmp(why, "psi-memory-full-avg10-1.25"));
	CHECK(feed(&s, "guest-sample /proc/pressure/io some=avg10=9.99=avg60=1.00") == DEEP_NONE);
	CHECK(deep_sample_line(&s, "guest-sample /proc/pressure/io some=avg10=10.00=avg60=1.00 full=avg10=1.00", why, sizeof(why)) == DEEP_T5_IO);
	CHECK(feed(&s, "guest-sample /proc/pressure/cpu some=avg10=99.00") == DEEP_NONE);   /* cpu pressure is not a trigger */

	/* T6: procs_blocked >= 8 in two consecutive samples, once per streak */
	CHECK(feed(&s, "guest-sample /proc/stat cpu=1,2,3 procs_running=2 procs_blocked=9") == DEEP_NONE);
	CHECK(deep_sample_line(&s, "guest-sample /proc/stat cpu=1,2,3 procs_running=2 procs_blocked=12", why, sizeof(why)) == DEEP_T6_BLOCKED);
	CHECK(!strcmp(why, "procs-blocked-12"));
	CHECK(feed(&s, "guest-sample /proc/stat procs_blocked=12") == DEEP_NONE);           /* same streak: not again */
	CHECK(feed(&s, "guest-sample /proc/stat procs_blocked=1") == DEEP_NONE);
	CHECK(feed(&s, "guest-sample /proc/stat procs_blocked=8") == DEEP_NONE);            /* a new streak needs two */
	CHECK(feed(&s, "guest-sample /proc/stat procs_blocked=7") == DEEP_NONE);

	/* T4 by allocstall delta >= 20 per sample: the first sample only sets the baseline */
	CHECK(feed(&s, "guest-sample /proc/loadavg 1=1=1") == DEEP_NONE);
	CHECK(feed(&s, "guest-sample /proc/vmstat allocstall_normal=100 allocstall_movable=10 pgsteal_direct=500") == DEEP_NONE);
	CHECK(feed(&s, "guest-sample /proc/loadavg 1=1=1") == DEEP_NONE);
	CHECK(feed(&s, "guest-sample /proc/vmstat allocstall_normal=110 allocstall_movable=15") == DEEP_NONE);   /* +15 */
	CHECK(deep_sample_line(&s, "guest-sample /proc/vmstat allocstall_dma32=0 pgsteal_direct=600", why, sizeof(why)) == DEEP_NONE);
	CHECK(feed(&s, "guest-sample /proc/loadavg 1=1=1") == DEEP_NONE);
	CHECK(deep_sample_line(&s, "guest-sample /proc/vmstat allocstall_normal=140 allocstall_movable=16", why, sizeof(why)) == DEEP_T4_RECLAIM);   /* +30 +1 */
	CHECK(!strcmp(why, "allocstall-delta-31"));

	/* T4 by low MemFree with direct reclaim rising in the same sample */
	CHECK(feed(&s, "guest-sample /proc/loadavg 1=1=1") == DEEP_NONE);
	CHECK(feed(&s, "guest-sample /proc/vmstat pgsteal_direct=700") == DEEP_NONE);        /* rising: 600 -> 700 */
	CHECK(deep_sample_line(&s, "guest-sample /proc/meminfo MemFree=31000k MemAvailable=100000k", why, sizeof(why)) == DEEP_T4_RECLAIM);
	CHECK(!strcmp(why, "memfree-31000k-direct-reclaim"));
	CHECK(feed(&s, "guest-sample /proc/loadavg 1=1=1") == DEEP_NONE);
	CHECK(feed(&s, "guest-sample /proc/vmstat pgsteal_direct=700") == DEEP_NONE);        /* flat: no reclaim */
	CHECK(feed(&s, "guest-sample /proc/meminfo MemFree=31000k") == DEEP_NONE);
	CHECK(feed(&s, "guest-sample /proc/loadavg 1=1=1") == DEEP_NONE);
	CHECK(feed(&s, "guest-sample /proc/vmstat pgsteal_direct=800") == DEEP_NONE);
	CHECK(feed(&s, "guest-sample /proc/meminfo MemFree=900000k") == DEEP_NONE);          /* plenty free */
	CHECK(feed(&s, "some other line") == DEEP_NONE && feed(&s, "guest-sample") == DEEP_NONE && feed(&s, "guest-sample /proc/stat") == DEEP_NONE);
}

int main(void) {
	gate();
	t1();
	core_line();
	markers();
	samples();
	if (failures) {
		fprintf(stderr, "deep-trigger: %d failure(s)\n", failures);
		return 1;
	}
	puts("deep-trigger: all checks passed");
	return 0;
}
