#define PS5WL_PS5 1
#define PS5WL_PROFILE 1
#include "../../common/ps5log/thread_profile.h"

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static char log_lines[2048];
static unsigned reports;
void ps5log(const char *fmt, ...)
{
	char line[300];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	assert(strlen(log_lines) + strlen(line) + 2 < sizeof(log_lines));
	strcat(log_lines, line);
	strcat(log_lines, "\n");
	reports++;
}

int main(void)
{
	static const char *const reasons[] = { "event-loop", "pipe", "work" };
	struct thread_profile p;
	thread_profile_init_reasons(&p, "ps5wl-main", reasons);
	thread_profile_duration(&p, TPROF_POLL, 120000000, 7000000, 12345);
	thread_profile_duration(&p, TPROF_POLL, 40000000, 10000000, 12400);
	assert(p.reason[TPROF_POLL].n == 2);
	assert(p.reason[TPROF_POLL].cpu_ns == 17000000);
	assert(p.reason[TPROF_POLL].off_ns == 143000000);
	assert(p.reason[TPROF_POLL].longest_ns == 120000000);
	assert(p.reason[TPROF_POLL].longest_at_ms == 12345);
	thread_profile_duration(&p, TPROF_WORK, 10000000, 20000000, 12500);
	assert(p.reason[TPROF_WORK].cpu_ns == 10000000 && p.reason[TPROF_WORK].off_ns == 0);
	thread_profile_report(&p, p.window_ns + 14999999999ull, 0);
	assert(reports == 0);
	thread_profile_report(&p, p.window_ns + 15000000000ull, 0);
	assert(reports == TPROF_REASON_COUNT);
	assert(strstr(log_lines, "name=ps5wl-main wait=event-loop n=2 oncpu_ms=17 offcpu_ms=143"));
	assert(strstr(log_lines, "max_ms=120 max_at_ms=12345"));
	assert(strstr(log_lines, "wait=work n=1 oncpu_ms=10 offcpu_ms=0"));
	assert(p.reason[TPROF_POLL].n == 0);
	puts("ps5-profile-thread: PASS");
	return 0;
}
