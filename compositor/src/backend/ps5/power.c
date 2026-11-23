#include "power.h"
#include "ps5log.h"
#include <time.h>
/* PowerTick(void): shipping PS5 call pattern, TokenStation5 f4b2af4b9fc4,
 * ps5/title.cpp keep_awake(), every 10 s. PS4 Cast 1057d0674765 calls it
 * every frame, including its idle lobby (app/src/main.c).
 * Getter no-argument ABI verified on firmware 10.60 through read-only SDK
 * mdbg_copyout: build/ps5/evidence/power-abi.log. It returns cached seconds in
 * eax, or 0xffff when its shared state is absent/negative; no output pointer. */
extern int sceSystemServicePowerTick(void);
extern int sceShellCoreUtilGetAutoPowerDownRemainingSeconds(void);
int ps5_power_remaining_seconds(void) {
 return sceShellCoreUtilGetAutoPowerDownRemainingSeconds();
}
int ps5_power_activity(void) {
 return sceSystemServicePowerTick();
}
/* The periodic refresh runs every 10 s.  Default (PS5WL_POWER_TRACE=0): quiet.  With the power_trace option: the startup line and
 * one line per 60 s with the cached auto-power-down remaining seconds read just BEFORE and just AFTER the tick, plus the minimum
 * and maximum seen, so a countdown that is not being reset (or a getter that never changes) shows in the 9530 stream. */
#ifndef PS5WL_POWER_TRACE
#define PS5WL_POWER_TRACE 0
#endif
void ps5_power_refresh(const char *reason) {
 int before = ps5_power_remaining_seconds();
 int tick = ps5_power_activity();
 int after = ps5_power_remaining_seconds();
#if PS5WL_POWER_TRACE
 static int min_seen = 0x7fffffff, max_seen = -1;
 static unsigned ticks;
 static long last_log_ms = -60000;
 struct timespec ts;
 clock_gettime(CLOCK_MONOTONIC, &ts);
 long now_ms = (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
 ticks++;
 for (int i = 0; i < 2; i++) {
  int v = i ? after : before;
  if (v != 0xffff && v < min_seen) min_seen = v;
  if (v != 0xffff && v > max_seen) max_seen = v;
 }
 if (reason[0] != 'p' || now_ms - last_log_ms >= 60000) {     /* "startup" always, "periodic" once a minute */
  last_log_ms = now_ms;
  ps5log("power %s ticks=%u remaining_before=%d tick_rc=%#x remaining_after=%d min=%d max=%d (65535 = state absent)",
   reason, ticks, before, tick, after, min_seen == 0x7fffffff ? -1 : min_seen, max_seen);
 }
#else
 (void)reason; (void)before; (void)tick; (void)after;
#endif
}
