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

#endif
