/* The frontend beacon (src/fe_beacon.c) on the host: line format and length, the one-per-second cadence with the every-fifth-second extras, the RADV
 * state exports found by dlsym (present here, as stubs) and tolerated when absent (the weak producers this test does not define), the ctl and diag
 * accessors, and the ring of the last beacons. Built with -rdynamic so dlsym(RTLD_DEFAULT) sees the stubs. */
#define _GNU_SOURCE
#include "../src/fe_beacon.h"
#include "ps5log.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s (line %d)\n", #cond, __LINE__); failures++; } } while (0)

/* Mesa 0076 and 0078 exports (stubs with the real line shape; one line each), and 0075's two-line state. */
static int stubs_enabled;
int ps5wl_radv_prt_state(char *out, size_t size);
int ps5wl_radv_queue_state(char *out, size_t size);
int ps5wl_radv_sce_state(char *out, size_t size);
int ps5wl_radv_prt_state(char *out, size_t size) {
	snprintf(out, size, "prt aperture_mib=4096 sparse_mib=0 bound_mib=0 bind=0/0/0 infl=0 infl_op=none infl_age_ms=0 waiters=0");
	return 1;
}
int ps5wl_radv_queue_state(char *out, size_t size) {
	snprintf(out, size, "gpuq sub=10 done=9 infl=1 oldest_ms=5 ring_head=3 defer=0/0 agc=1/0/0x0/10 kick=1/0/5 lost=0 occ=1/0/0/0/0");
	return 1;
}
int ps5wl_radv_sce_state(char *out, size_t size) {
	snprintf(out, size, "sce call=map n=3 fail=0 us_sum=30 us_max=20 hist=3/0/0/0 infl=0\nsce call=alloc n=1 fail=0 us_sum=5 us_max=5 hist=1/0/0/0 infl=0");
	return 2;
}
/* The session accessors: strong definitions override the weak references in fe_beacon.c. */
unsigned ps5wl_session_diag_skipped(void);
unsigned ps5wl_session_diag_skipped(void) { return 7; }
int ps5wl_fe_ctl_inflight(char *buf, size_t cap);
int ps5wl_fe_ctl_inflight(char *buf, size_t cap) { return snprintf(buf, cap, "boot/0@1a2b:4321"); }
int ps5wl_fe_ctl_lines(char *buf, size_t cap);
int ps5wl_fe_ctl_lines(char *buf, size_t cap) { return snprintf(buf, cap, "ctl op=state n=5 err=0 us_sum=50 us_max=20\nctl op=boot n=1 err=0 us_sum=9 us_max=9") > 0 ? 2 : 0; }
int ps5wl_fe_rammap_lines(char *buf, size_t cap);
int ps5wl_fe_rammap_lines(char *buf, size_t cap) { return snprintf(buf, cap, "rammap maps=3 mib=96 win=1 ptpages=4 q=0") > 0 ? 1 : 0; }

static char *slurp(const char *path) {
	FILE *f = fopen(path, "r");
	if (!f) return NULL;
	static char buf[1 << 16];
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	buf[n] = '\0';
	fclose(f);
	return buf;
}

static unsigned count(const char *text, const char *needle) {
	unsigned n = 0;
	for (const char *p = text; (p = strstr(p, needle)); p += strlen(needle)) n++;
	return n;
}

static void format(void) {
	struct fe_beacon_sample s = {
		.seq = UINT64_MAX, .up_ms = UINT64_MAX, .rss_kb = INT64_MAX, .vsz_kb = INT64_MAX, .thr = 2147483647, .flex_avail = INT64_MAX,
		.diag_skipped = 4294967295u, .hb_age_ms = INT64_MAX, .win = 1, .win_off_ms = INT64_MAX,
		.ring_head = UINT64_MAX, .lost_lines = UINT64_MAX, .stderr_lines = UINT64_MAX, .stderr_bytes = UINT64_MAX,
	};
	snprintf(s.ctl_inflight, sizeof(s.ctl_inflight), "snapshot/9999999999@ffffff:99999999999999999999");
	char line[FE_BEACON_LINE_MAX + 1];
	const size_t n = fe_beacon_format(line, sizeof(line), &s);
	CHECK(n == strlen(line) && n < FE_BEACON_LINE_MAX);
	CHECK(!strncmp(line, "fe: beacon seq=", 15));
	static const char *const keys[] = {" up_ms=", " rss_kb=", " vsz_kb=", " thr=", " flex_avail=", " diag_skipped=", " hb_age_ms=", " win=", " win_off_ms=",
		" ring_head=", " lost_lines=", " stderr_lines=", " stderr_bytes=", " ctl_inflight="};
	for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
		CHECK(strstr(line, keys[i]) != NULL);
	/* a tiny buffer: truncated, terminated, never over */
	char small[24];
	CHECK(fe_beacon_format(small, sizeof(small), &s) == sizeof(small) - 1 && small[sizeof(small) - 1] == '\0');
	struct fe_beacon_sample zero = {0};
	fe_beacon_format(line, sizeof(line), &zero);
	CHECK(strstr(line, "ctl_inflight=0") != NULL);   /* an empty in-flight record reads 0 */
}

/* The RSS split: BL4's 2026-12-19 numbers (rss 16,733,184 kB, prt sparse_mib=4394 bound_mib=466), the clamps and every way the input can be missing. */
static void rss_split(void) {
	char out[200];
	size_t n = fe_rss_split_format(out, sizeof(out), 16733184, "prt aperture_mib=196608 sparse_mib=4394 bound_mib=466 bind=2853/2853/0");
	CHECK(n == strlen(out));
	CHECK(!strcmp(out, "fe: rss-split rss_kb=16733184 prt_zero_alias_kb=4022272 rss_less_alias_kb=12710912"));
	/* nothing sparse: no alias */
	CHECK(fe_rss_split_format(out, sizeof(out), 11702272, "prt aperture_mib=4096 sparse_mib=0 bound_mib=0") > 0);
	CHECK(strstr(out, "prt_zero_alias_kb=0 rss_less_alias_kb=11702272") != NULL);
	/* bound above sparse (a bound page of a buffer already destroyed): clamped, never negative */
	CHECK(fe_rss_split_format(out, sizeof(out), 1000, "prt sparse_mib=1 bound_mib=9") > 0 && strstr(out, "prt_zero_alias_kb=0 rss_less_alias_kb=1000") != NULL);
	/* alias larger than RSS: clamped at zero */
	CHECK(fe_rss_split_format(out, sizeof(out), 1000, "prt sparse_mib=4096 bound_mib=0") > 0 && strstr(out, "rss_less_alias_kb=0") != NULL);
	/* missing or malformed input: no line */
	CHECK(fe_rss_split_format(out, sizeof(out), -1, "prt sparse_mib=1 bound_mib=0") == 0 && out[0] == '\0');
	CHECK(fe_rss_split_format(out, sizeof(out), 5, "prt aperture_mib=1 bound_mib=0") == 0);
	CHECK(fe_rss_split_format(out, sizeof(out), 5, "prt sparse_mib=1") == 0);
	CHECK(fe_rss_split_format(out, sizeof(out), 5, "prt sparse_mib=x bound_mib=0") == 0);
	CHECK(fe_rss_split_format(out, sizeof(out), 5, "prt sparse_mib=1 bound_mib=") == 0);
	CHECK(fe_rss_split_format(out, sizeof(out), 5, NULL) == 0);
	/* a tiny buffer: cut, terminated */
	char tiny[20];
	CHECK(fe_rss_split_format(tiny, sizeof(tiny), 1000, "prt sparse_mib=4 bound_mib=0") == sizeof(tiny) - 1 && tiny[sizeof(tiny) - 1] == '\0');
	CHECK(fe_rss_split_format(tiny, 0, 1000, "prt sparse_mib=4 bound_mib=0") == 0);
}

int main(void) {
	format();
	rss_split();
	CHECK(freopen("fe-beacon-test.log", "w", stderr) != NULL);
	(void)stubs_enabled;

	/* 12 seconds of 100 ms watchdog wakeups: one beacon per second (the first at once), and the every-fifth extras */
	const uint64_t head0 = ps5log_ring_head();
	for (long ms = 1000; ms <= 12000; ms += 100)
		ps5wl_fe_beacon_tick(ms, ms - 40);
	fflush(stderr);
	const uint64_t lines = ps5log_ring_head() - head0;
	char *log = slurp("fe-beacon-test.log");
	CHECK(log != NULL);
	if (log) {
		CHECK(count(log, "fe: beacon seq=") == 12);
		CHECK(count(log, "fe: prt aperture_mib=4096") == 12);              /* every beacon */
		CHECK(count(log, "fe: gpuq sub=10") == 12);
		CHECK(count(log, "fe: sce call=map") == 2 && count(log, "fe: sce call=alloc") == 2);   /* seq 5 and 10 */
		CHECK(count(log, "fe: ctl op=state") == 2 && count(log, "fe: ctl op=boot") == 2);
		CHECK(count(log, "fe: rammap maps=3") == 2);
		CHECK(count(log, "fe: ps5wl identity: launcher=") == 1);           /* seq 1 of the 12: once a minute */
		CHECK(strstr(log, "diag_skipped=7") != NULL && strstr(log, "ctl_inflight=boot/0@1a2b:4321") != NULL);
		CHECK(strstr(log, "hb_age_ms=40") != NULL);
		CHECK(strstr(log, "up_ms=0 ") != NULL && strstr(log, "up_ms=11000 ") != NULL);
		/* ring_head in the beacons follows the ring: the later beacon is further on */
		const char *first = strstr(log, "ring_head="), *last = first;
		for (const char *p = first; p; p = strstr(p + 1, "ring_head=")) last = p;
		CHECK(first && last != first && strtoull(last + 10, NULL, 10) > strtoull(first + 10, NULL, 10));
		/* no line the beacon prints is longer than the limit (prefix "[ms] name: " added by ps5log) */
		unsigned long longest = 0;
		for (const char *l = log; *l;) {
			const char *e = strchr(l, '\n');
			if (!e) break;
			if ((unsigned long)(e - l) > longest) longest = (unsigned long)(e - l);
			l = e + 1;
		}
		CHECK(longest < FE_BEACON_LINE_MAX + 40);
	}
	/* 12 beacons + 12 prt + 12 gpuq + 4 sce + 4 ctl + 2 rammap + 1 identity, no flip line (not linked) */
	CHECK(lines == 12 + 12 + 12 + 4 + 4 + 2 + 1);

	/* the ring of recent beacons: the last 8, oldest first, newline-terminated */
	static char recent[8 * (FE_BEACON_LINE_MAX + 2) + 1];
	const size_t got = ps5wl_fe_beacon_recent(8, recent, sizeof(recent));
	CHECK(got == strlen(recent) && count(recent, "\n") == 8);
	CHECK(strstr(recent, "fe: beacon seq=5 ") != NULL && strstr(recent, "fe: beacon seq=12 ") != NULL && strstr(recent, "seq=4 ") == NULL);
	CHECK(strstr(recent, "seq=5 ") < strstr(recent, "seq=12 "));
	CHECK(ps5wl_fe_beacon_recent(2, recent, sizeof(recent)) > 0 && count(recent, "\n") == 2 && strstr(recent, "seq=11 ") != NULL);
	char tiny[40];
	CHECK(ps5wl_fe_beacon_recent(8, tiny, sizeof(tiny)) == 0 && tiny[0] == '\0');   /* a line that does not fit is dropped, never cut */

	/* a tick inside the same second does nothing */
	const uint64_t before = ps5log_ring_head();
	ps5wl_fe_beacon_tick(12050, 12000);
	CHECK(ps5log_ring_head() == before);
	remove("fe-beacon-test.log");
	if (failures) {
		fprintf(stdout, "fe-beacon: %d failure(s)\n", failures);
		return 1;
	}
	puts("fe-beacon: all checks passed");
	return 0;
}
