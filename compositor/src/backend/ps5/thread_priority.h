#ifndef PS5WL_PS5_THREAD_PRIORITY_H
#define PS5WL_PS5_THREAD_PRIORITY_H

#include <pthread.h>
#include <sched.h>
#include "ps5log.h"

/* Sony RT priorities sort numerically ascending. Keep the 700 system/app
 * default unchanged and run a demoted UI thread ahead of the guest band
 * (711+) without competing with the console's own priority-700 work. */
static inline void ps5_ui_thread_priority(const char *role) {
 enum { floor = 705 };
 pthread_t self = pthread_self();
 struct sched_param param;
 int policy;
 int rc = pthread_getschedparam(self, &policy, &param);
 if (rc) {
  ps5log("ui sched %s: read failed rc=%d", role, rc);
  return;
 }
 ps5log("ui sched %s: policy=%d priority=%d", role, policy, param.sched_priority);
 if ((policy != SCHED_FIFO && policy != SCHED_RR) || param.sched_priority <= floor) return;

 param.sched_priority = floor;
 rc = pthread_setschedparam(self, SCHED_RR, &param);
 if (rc) {
  ps5log("ui sched %s: set RR/%d failed rc=%d", role, floor, rc);
  return;
 }
 rc = pthread_getschedparam(self, &policy, &param);
 if (rc) ps5log("ui sched %s: read after set failed rc=%d", role, rc);
 else ps5log("ui sched %s: after set RR/%d policy=%d priority=%d", role, floor, policy, param.sched_priority);
}

/* The real-time level of the input thread: the core's own (core/target/ps5/ps5_pri.c LKL_PRI_REALTIME, user ruling 18 Dec: real-time is
 * 680), better than the 700 every other compositor / gpud / Sony thread runs at, worse than the 68 of Sony's kernel threads, and better
 * than every guest thread (711+).  A FIFO thread at 700 is never preempted by an equal one (no time slice) and queues behind it for a CPU
 * of the compositor's small cpuset ({0,1,2,4,6}); at 680 the input thread takes a CPU from any of them the moment the SDK has a sample.
 * It runs for tens of microseconds per 4 ms poll and sleeps between, so it cannot starve the threads it outranks.  The steps are tried in
 * order and the first the kernel accepts stays: a refusal leaves the thread where it was (the outcome is logged either way). */
#define PS5_INPUT_PRIORITY_REALTIME 680
static inline void ps5_priority_ladder(const char *role, const int *steps, unsigned count) {
 pthread_t self = pthread_self();
 struct sched_param param;
 int policy;
 int rc = pthread_getschedparam(self, &policy, &param);
 if (rc) {
  ps5log("rt sched %s: read failed rc=%d", role, rc);
  return;
 }
 ps5log("rt sched %s: policy=%d priority=%d", role, policy, param.sched_priority);
 const int before = param.sched_priority;
 for (unsigned i = 0; i < count; ++i) {
  if (before <= steps[i]) return;              /* already at least this good */
  param.sched_priority = steps[i];
  rc = pthread_setschedparam(self, SCHED_FIFO, &param);
  if (rc) {
   ps5log("rt sched %s: set FIFO/%d failed rc=%d", role, steps[i], rc);
   continue;
  }
  rc = pthread_getschedparam(self, &policy, &param);
  if (rc) ps5log("rt sched %s: read after set failed rc=%d", role, rc);
  else ps5log("rt sched %s: after set FIFO/%d policy=%d priority=%d", role, steps[i], policy, param.sched_priority);
  return;
 }
}
static inline void ps5_rt_thread_priority(const char *role) {
 static const int steps[] = { PS5_INPUT_PRIORITY_REALTIME, 690, 699 };
 ps5_priority_ladder(role, steps, sizeof(steps) / sizeof(steps[0]));
}

/* The threads whose work is a deadline of the display (the display thread: SubmitFlip, the idle clock, recovery; the VideoOut flip waiter, which only
 * relays an event) sit at 690: behind the input thread (680), ahead of the 700 band that gpud's workers and Mesa's threads share, and level with the audio
 * sink (690; all short bursts).  The wlroots thread and the render-wait worker go just ahead of that band (699): they must not wait
 * for a gpud worker that is burning a CPU, but they are long-running (scene builds), so they stay below the real-time class. The session thread gets
 * the same 699 so a quit is served under CPU contention.  Steps are tried in order; a refusal leaves the thread where it was (logged either way). */
static inline void ps5_display_thread_priority(const char *role) {
 static const int steps[] = { 690, 695, 699 };
 ps5_priority_ladder(role, steps, sizeof(steps) / sizeof(steps[0]));
}
static inline void ps5_ahead_of_workers_priority(const char *role) {
 static const int steps[] = { 699 };
 ps5_priority_ladder(role, steps, sizeof(steps) / sizeof(steps[0]));
}

#endif
