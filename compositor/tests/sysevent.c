/* sysevent.c against a scripted SystemService: every event is logged raw, the revalidation signal fires on events,
 * UI-flag changes and status failures only, and the polling thread publishes a generation and stops cleanly. */
#include "../src/backend/ps5/sysevent.h"

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct script {
 int status_rc, receive_rc, receive_fail_after;  /* receive fails once this many events were delivered in a poll */
 int32_t event_num;
 uint8_t overlaid, background;
 int32_t types[PS5_SYSEVENT_MAX_PER_POLL + 8];
 unsigned delivered;                              /* events handed out since the last status call */
};
static struct script sc;
static char lines[256][256];
static unsigned nlines;
static unsigned status_calls, receive_calls;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;

static int get_status(void *ctx, void *status) {
 (void)ctx;
 pthread_mutex_lock(&mu);
 ++status_calls;
 sc.delivered = 0;
 int rc = sc.status_rc;
 if (!rc) {
  memcpy(status, &sc.event_num, 4);
  ((uint8_t *)status)[4] = sc.overlaid;
  ((uint8_t *)status)[5] = sc.background;
 }
 pthread_mutex_unlock(&mu);
 return rc;
}
static int receive(void *ctx, void *event) {
 (void)ctx;
 pthread_mutex_lock(&mu);
 ++receive_calls;
 int rc = 0;
 if (sc.receive_rc && (int)sc.delivered >= sc.receive_fail_after) rc = sc.receive_rc;
 else {
  memcpy(event, &sc.types[sc.delivered], 4);
  for (unsigned i = 0; i < 40; ++i) ((uint8_t *)event)[4 + i] = (uint8_t)(0xa0 + i + sc.delivered);
  ++sc.delivered;
 }
 pthread_mutex_unlock(&mu);
 return rc;
}
static void logf_(void *ctx, const char *line) {
 (void)ctx;
 pthread_mutex_lock(&mu);
 if (nlines < 256) snprintf(lines[nlines++], sizeof(lines[0]), "%s", line);
 pthread_mutex_unlock(&mu);
}
static unsigned backgrounds, pre_suspends, resumes;
static void background_(void *ctx) { (void)ctx; ++backgrounds; }
static void pre_suspend_(void *ctx) { (void)ctx; ++pre_suspends; }
static void resumed_(void *ctx) { (void)ctx; ++resumes; }
static atomic_uint stops;
static void stopped_(void *ctx) { (void)ctx; atomic_fetch_add(&stops, 1); }
static const struct ps5_sysevent_api api = { get_status, receive, logf_, background_, pre_suspend_, resumed_, stopped_ };

static bool has(const char *needle) {
 for (unsigned i = 0; i < nlines; ++i) if (strstr(lines[i], needle)) return true;
 return false;
}
static void reset(void) { memset(&sc, 0, sizeof(sc)); nlines = 0; status_calls = receive_calls = 0; }

static void test_poll(void) {
 struct ps5_sysevent_state *s = calloc(1, sizeof(*s));
 struct ps5_sysevent_result r;
 reset();
 ps5_sysevent_init(s);

 /* first poll: nothing pending; the raw status is logged, nothing to revalidate */
 ps5_sysevent_poll(s, &api, NULL, &r);
 assert(!r.events && !r.ui_changed && !r.failed && !r.revalidate);
 assert(nlines == 1 && has("sysevent status eventNum=0 overlaid=0 background=0 raw=00.00.00.00"));
 ps5_sysevent_poll(s, &api, NULL, &r);          /* unchanged: no log spam */
 assert(!r.revalidate && nlines == 1);

 /* two events: raw type and the first data bytes of each, in order, then revalidate */
 sc.event_num = 2; sc.types[0] = 0x10000000; sc.types[1] = 0x10000017;
 ps5_sysevent_poll(s, &api, NULL, &r);
 assert(r.events == 2 && r.revalidate && !r.ui_changed && receive_calls == 2);
 assert(has("event 1/2 type=0x10000000 data=a0.a1.a2.a3"));
 assert(has("event 2/2 type=0x10000017 data=a1.a2.a3.a4"));
 assert(has("sysevent status eventNum=2"));
 sc.event_num = 0;
 ps5_sysevent_poll(s, &api, NULL, &r);
 assert(!r.revalidate && s->events == 2);

 /* UI overlay / background flags: a change is a revalidation, steady state is not */
 sc.overlaid = 1;
 ps5_sysevent_poll(s, &api, NULL, &r);
 assert(r.ui_changed && r.revalidate && !r.events && has("sysevent ui overlaid=1 background=0"));
 ps5_sysevent_poll(s, &api, NULL, &r);
 assert(!r.ui_changed && !r.revalidate);
 sc.background = 1; sc.overlaid = 0;
 ps5_sysevent_poll(s, &api, NULL, &r);
 assert(r.ui_changed && r.revalidate && s->background && !s->overlaid);

 /* a failing GetStatus is reported once, then again when it recovers */
 unsigned before = nlines;
 sc.status_rc = 0x80020002;
 ps5_sysevent_poll(s, &api, NULL, &r);
 assert(r.failed && r.revalidate && !r.events && nlines == before + 1 && has("GetStatus rc=0x80020002"));
 ps5_sysevent_poll(s, &api, NULL, &r);
 assert(!r.failed && !r.revalidate && nlines == before + 1);
 sc.status_rc = 0;
 ps5_sysevent_poll(s, &api, NULL, &r);
 assert(r.revalidate && has("GetStatus recovered rc=0 after rc=0x80020002"));

 /* ReceiveEvent failing mid-drain: the delivered events count, the failure is logged once */
 reset(); ps5_sysevent_init(s);
 sc.event_num = 3; sc.types[0] = 0x10000003; sc.receive_rc = 0x80020005; sc.receive_fail_after = 1;
 ps5_sysevent_poll(s, &api, NULL, &r);
 assert(r.events == 1 && r.revalidate && receive_calls == 2 && has("ReceiveEvent rc=0x80020005 at 1/3"));
 /* a persistent failure from the first receive is logged once, not once per poll */
 reset(); ps5_sysevent_init(s);
 sc.event_num = 1; sc.receive_rc = 0x80020005; sc.receive_fail_after = 0;
 for (unsigned i = 0; i < 5; ++i) {
  ps5_sysevent_poll(s, &api, NULL, &r);
  assert(!r.events && !r.revalidate);
 }
 {
  unsigned n = 0;
  for (unsigned i = 0; i < nlines; ++i) if (strstr(lines[i], "ReceiveEvent rc=")) ++n;
  assert(n == 1 && receive_calls == 5);
 }

 /* a runaway eventNum is capped */
 reset(); ps5_sysevent_init(s);
 sc.event_num = 100000;
 for (unsigned i = 0; i < PS5_SYSEVENT_MAX_PER_POLL + 8; ++i) sc.types[i] = 0x10000000 + i;
 ps5_sysevent_poll(s, &api, NULL, &r);
 assert(r.events == PS5_SYSEVENT_MAX_PER_POLL && receive_calls == PS5_SYSEVENT_MAX_PER_POLL && has("capped"));
 free(s);
 puts("PASS sysevent poll: raw event log, revalidation signal, status/receive failures, cap");
}

static void poll_event(struct ps5_sysevent_state *s, int32_t type) {
 struct ps5_sysevent_result r;
 sc.event_num = type != 0; sc.types[0] = type;
 ps5_sysevent_poll(s, &api, NULL, &r);
 sc.event_num = 0;
}
static void test_lifecycle(void) {
 struct ps5_sysevent_state *s = calloc(1, sizeof(*s));
 reset(); ps5_sysevent_init(s);
 backgrounds = pre_suspends = resumes = 0;

 /* to the background and back, twice: told once each time, nothing about a suspension */
 for (unsigned i = 0; i < 2; ++i) {
  sc.background = 1; poll_event(s, 0); poll_event(s, 0);
  sc.background = 0; poll_event(s, 0);
 }
 assert(backgrounds == 2 && !pre_suspends && !resumes);

 /* rest mode: suspended after the answer, the resume event ends it; a second resume event is nothing new */
 poll_event(s, PS5_SYSEVENT_PRE_SUSPEND);
 assert(pre_suspends == 1 && !resumes);
 poll_event(s, 0);
 assert(!resumes);
 poll_event(s, PS5_SYSEVENT_RESUME);
 poll_event(s, PS5_SYSEVENT_RESUME);
 assert(resumes == 1);

 /* the console did not go through with it: running on for PS5_SYSEVENT_UNSUSPENDED_POLLS polls ends it too */
 poll_event(s, PS5_SYSEVENT_PRE_SUSPEND);
 for (unsigned i = 0; i < PS5_SYSEVENT_UNSUSPENDED_POLLS - 1; ++i) poll_event(s, 0);
 assert(pre_suspends == 2 && resumes == 1);
 poll_event(s, 0);
 assert(resumes == 2);
 for (unsigned i = 0; i < PS5_SYSEVENT_UNSUSPENDED_POLLS; ++i) poll_event(s, 0);
 assert(resumes == 2);

 /* a second warning is answered too and starts the wait again; one resume ends both */
 poll_event(s, PS5_SYSEVENT_PRE_SUSPEND);
 for (unsigned i = 0; i < PS5_SYSEVENT_UNSUSPENDED_POLLS / 2; ++i) poll_event(s, 0);
 poll_event(s, PS5_SYSEVENT_PRE_SUSPEND);
 for (unsigned i = 0; i < PS5_SYSEVENT_UNSUSPENDED_POLLS - 1; ++i) poll_event(s, 0);
 assert(pre_suspends == 4 && resumes == 2);
 poll_event(s, PS5_SYSEVENT_RESUME);
 poll_event(s, 0);
 assert(resumes == 3);

 /* the warning comes before the background flag: the flag must not undo what pre_suspend did */
 poll_event(s, PS5_SYSEVENT_PRE_SUSPEND);
 sc.background = 1; poll_event(s, 0);
 assert(pre_suspends == 5 && backgrounds == 2 && resumes == 3);
 poll_event(s, PS5_SYSEVENT_RESUME);
 assert(backgrounds == 2 && resumes == 4);
 free(s);
 puts("PASS sysevent lifecycle: background, pre-suspend, resume by event and by running on");
}

static atomic_uint thread_inits;
static void thread_init(void) { atomic_fetch_add(&thread_inits, 1); }
static void nap(unsigned ms) { struct timespec t = { 0, (long)ms * 1000000L }; nanosleep(&t, NULL); }
static unsigned calls_now(void) { pthread_mutex_lock(&mu); unsigned n = status_calls; pthread_mutex_unlock(&mu); return n; }

static void test_monitor(void) {
 reset();
 struct ps5_sysevent_monitor *m = ps5_sysevent_monitor_start(&api, NULL, 10, thread_init);
 assert(m);
 nap(100);
 assert(atomic_load(&thread_inits) == 1 && calls_now() >= 3);
 const uint64_t quiet = ps5_sysevent_monitor_generation(m);
 assert(quiet <= 1);                              /* the first poll's status log is not a revalidation */
 pthread_mutex_lock(&mu); sc.event_num = 1; sc.types[0] = 0x10000000; sc.overlaid = 1; pthread_mutex_unlock(&mu);
 nap(100);
 assert(ps5_sysevent_monitor_generation(m) > quiet && ps5_sysevent_monitor_overlaid(m));
 pthread_mutex_lock(&mu); sc.event_num = 0; pthread_mutex_unlock(&mu);
 nap(60);
 const uint64_t settled = ps5_sysevent_monitor_generation(m);
 nap(100);
 assert(ps5_sysevent_monitor_generation(m) == settled);   /* steady state: no further revalidation */
 ps5_sysevent_monitor_stop(m);
 nap(100);
 const unsigned stopped = calls_now();
 nap(100);
 assert(calls_now() == stopped && atomic_load(&stops) == 1);                  /* the thread has exited (and freed the monitor) */
 puts("PASS sysevent monitor: generation published on events, steady state quiet, stop ends the thread");
}

int main(void) {
 test_poll();
 test_lifecycle();
 test_monitor();
 puts("SYSEVENT PASS");
 return 0;
}
