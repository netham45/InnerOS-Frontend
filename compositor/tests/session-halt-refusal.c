/* PS5 HALT refusal must keep the guest pages and donation owned until a
 * subsequent HALT succeeds; after 20 s halt_stuck ends the process. */
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-core.h>
#include <wlr/util/log.h>

#include "../src/session.h"

#ifndef PS5WL_PS5
#error This test exercises the PS5 RAMMAP HALT refusal path
#endif

static int done_count, halt_calls, returned_ram, detached, refusals;
static unsigned halt_budget;
static int refuse_errno;
/* The session's log lines, for the refusal-counter checks. */
static char logbuf[1 << 16];
static size_t loglen;
void _wlr_log(enum wlr_log_importance importance, const char *fmt, ...) {
	char line[512];
	va_list ap;
	(void)importance;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n < 0) return;
	if ((size_t)n >= sizeof(line)) n = sizeof(line) - 1;
	if (loglen + (size_t)n + 2 < sizeof(logbuf)) {
		memcpy(logbuf + loglen, line, (size_t)n);
		loglen += (size_t)n;
		logbuf[loglen++] = '\n';
		logbuf[loglen] = 0;
	}
}
static unsigned count_log(const char *needle) {
	unsigned n = 0;
	for (const char *at = logbuf; (at = strstr(at, needle)) != NULL; at += strlen(needle)) n++;
	return n;
}
/* session.c's weak test seams: a clock that advances 6 s per HALT call (when armed) and a 1 ms retry delay. */
static uint64_t fake_ms;
static unsigned fake_clock_step, fake_retry_ms;
uint64_t ps5wl_session_halt_clock_ms(void) { return fake_ms; }
unsigned ps5wl_session_halt_retry_ms(void) { return fake_retry_ms ? fake_retry_ms : 1000; }
_Noreturn void ps5_process_exit(int status) {
	fprintf(stderr, "unsafe process_exit(%d) during HALT refusal\n", status);
	abort();
}
void ps5_safety_grace(unsigned ms) { (void)ms; }
static int attach(void *ctx) { (void)ctx; return 0; }
static int donate(void *ctx) { (void)ctx; return 0; }
static int boot(void *ctx) { (void)ctx; return 0; }
static int halt_core(void *ctx, unsigned ms) {
	(void)ctx;
	halt_budget = ms;
	fake_ms += fake_clock_step;
	return ++halt_calls <= refusals ? refuse_errno : 0;
}
static int return_ram(void *ctx) { (void)ctx; returned_ram++; return 0; }
static int detach(void *ctx) { (void)ctx; detached++; return 0; }
static int guest_state(void *ctx) { (void)ctx; return PS5WL_GUEST_RUNNING; }
static void finished(void *ctx, bool clean) {
	(void)ctx;
	if (clean) done_count++;
}

static int check_case(struct wl_event_loop *loop, int halt_rc, bool destroy_during_refusal) {
	struct ps5wl_session_ops ops = {
		.attach = attach, .donate_ram = donate, .boot = boot,
		.guest_state = guest_state, .halt = halt_core,
		.ram_return = return_ram, .detach = detach,
	};
	struct ps5wl_session_config config = {
		.poll_ms = 10, .halt_timeout_ms = 30,
	};
	struct ps5wl_session *session = ps5wl_session_create(loop, &ops, &config, finished, NULL);
	if (!session || ps5wl_session_start(session) != 0) return 1;
	done_count = halt_calls = returned_ram = detached = 0;
	refusals = halt_rc ? 1 : 0;
	refuse_errno = halt_rc;
	/* No power button: quit proceeds directly to HALT on this thread. */
	ps5wl_session_quit(session, true);
	if (halt_calls != 1 || halt_budget != config.halt_timeout_ms) return 2;
	if (halt_rc && (done_count || returned_ram || detached ||
			ps5wl_session_state(session) == PS5WL_SESSION_DONE)) return 3;
	if (halt_rc && !destroy_during_refusal) {
		/* The timer retries without blocking the Wayland main loop. */
		if (wl_event_loop_dispatch(loop, 1500) < 0) return 4;
		if (halt_calls != 2) return 5;
	}
	/* Also exercise the no-event-loop path when a rejected HALT is still
	 * pending at display teardown: destroy retries before freeing session. */
	ps5wl_session_destroy(session);
	if (halt_rc && halt_calls != 2) return 6;
	if (done_count != (destroy_during_refusal ? 0 : 1) ||
			returned_ram != 1 || detached != 1) return 7;
	return 0;
}

/* HALT refused 24 rounds, each 6 s later: the first round, every 10th and one STUCK line at 20 s are
 * logged (never every round); then HALT 0 completes. No RAM_RETURN/DETACH/process_exit in between. */
static int counters_case(struct wl_event_loop *loop) {
	struct ps5wl_session_ops ops = {
		.attach = attach, .donate_ram = donate, .boot = boot,
		.guest_state = guest_state, .halt = halt_core,
		.ram_return = return_ram, .detach = detach,
	};
	struct ps5wl_session_config config = {.poll_ms = 10, .halt_timeout_ms = 30};
	struct ps5wl_session *session = ps5wl_session_create(loop, &ops, &config, finished, NULL);
	if (!session || ps5wl_session_start(session) != 0) return 1;
	done_count = halt_calls = returned_ram = detached = 0;
	refusals = 24;
	refuse_errno = -EBUSY;
	loglen = 0;
	logbuf[0] = 0;
	fake_ms = 1000000;
	fake_clock_step = 6000;
	fake_retry_ms = 1;
	ps5wl_session_quit(session, true);
	ps5wl_session_destroy(session); /* retries every round without a timer */
	fake_clock_step = 0;
	fake_retry_ms = 0;
	if (halt_calls != 25 || returned_ram != 1 || detached != 1) return 2;
	if (count_log("session: HALT refused n=1 after 0 s rc=-16") != 1) return 3;
	if (count_log("session: HALT refused n=10 after 54 s rc=-16") != 1) return 4;
	if (count_log("session: HALT refused n=20 after 114 s rc=-16") != 1) return 5;
	if (count_log("session: HALT refused n=") != 3) return 6; /* rounds 2-9 and 11-19 are silent */
	if (count_log("session: HALT STUCK after 20 s: the core still refuses (see the core: teardown refused lines above); retaining ownership") != 1) return 7;
	if (count_log("session: HALT succeeded after 24 refused rounds (") != 1) return 8;
	return 0;
}

/* A core that never stops refusing: halt_stuck runs once, 20 s after the first refusal, with the failed result already published and nothing released. */
static int stuck_calls, stuck_halts, stuck_released;
static struct ps5wl_session_result stuck_result;
static bool stuck_published;
static void on_stuck(void *data) {
	(void)data;
	stuck_calls++;
	stuck_halts = halt_calls;
	stuck_released = returned_ram + detached;
	stuck_published = !stuck_result.clean && stuck_result.halt_errno == EBUSY;
}
static int stuck_case(struct wl_event_loop *loop) {
	struct ps5wl_session_ops ops = {
		.attach = attach, .donate_ram = donate, .boot = boot,
		.guest_state = guest_state, .halt = halt_core,
		.ram_return = return_ram, .detach = detach,
	};
	struct ps5wl_session_config config = {.poll_ms = 10, .halt_timeout_ms = 30, .result = &stuck_result, .halt_stuck = on_stuck};
	struct ps5wl_session *session = ps5wl_session_create(loop, &ops, &config, finished, NULL);
	if (!session || ps5wl_session_start(session) != 0) return 1;
	done_count = halt_calls = returned_ram = detached = 0;
	refusals = 8;           /* the real hook does not return; here the session goes on, to be freed */
	refuse_errno = -EBUSY;
	stuck_result.clean = true;
	fake_ms = 1000000;
	fake_clock_step = 6000;
	fake_retry_ms = 1;
	ps5wl_session_quit(session, true);
	ps5wl_session_destroy(session);
	fake_clock_step = 0;
	fake_retry_ms = 0;
	if (stuck_calls != 1 || stuck_halts != 5) return 2;
	if (stuck_released != 0 || !stuck_published) return 3;
	return 0;
}

/* A non-retryable rc (not EBUSY/ETIMEDOUT) is a refusal too, and its class is logged; a short run
 * (<10 rounds, <20 s) logs the first round only and never STUCK. */
static int class_case(struct wl_event_loop *loop) {
	struct ps5wl_session_ops ops = {
		.attach = attach, .donate_ram = donate, .boot = boot,
		.guest_state = guest_state, .halt = halt_core,
		.ram_return = return_ram, .detach = detach,
	};
	struct ps5wl_session_config config = {.poll_ms = 10, .halt_timeout_ms = 30};
	struct ps5wl_session *session = ps5wl_session_create(loop, &ops, &config, finished, NULL);
	if (!session || ps5wl_session_start(session) != 0) return 1;
	done_count = halt_calls = returned_ram = detached = 0;
	refusals = 3;
	refuse_errno = -EIO;
	loglen = 0;
	logbuf[0] = 0;
	fake_ms = 5000000;
	fake_clock_step = 1000;
	fake_retry_ms = 1;
	ps5wl_session_quit(session, true);
	if (returned_ram || detached || done_count) return 2;
	ps5wl_session_destroy(session);
	fake_clock_step = 0;
	fake_retry_ms = 0;
	if (halt_calls != 4 || returned_ram != 1 || detached != 1) return 3;
	if (count_log("session: HALT refused n=1 after 0 s rc=-5 (non-retryable") != 1) return 4;
	if (count_log("session: HALT refused n=") != 1) return 5;
	if (count_log("HALT STUCK") != 0) return 6;
	return 0;
}

int main(void) {
	struct wl_event_loop *loop = wl_event_loop_create();
	if (!loop) return 1;
	const int results[] = {0, -EBUSY, -ETIMEDOUT};
	for (unsigned i = 0; i < sizeof(results) / sizeof(results[0]); i++) {
		int rc = check_case(loop, results[i], i == 2);
		if (rc) {
			fprintf(stderr, "HALT rc=%d check=%d\n", results[i], rc);
			return rc;
		}
	}
	int rc = counters_case(loop);
	if (rc) {
		fprintf(stderr, "refusal counters check=%d\nlog:\n%s", rc, logbuf);
		return 10 + rc;
	}
	rc = stuck_case(loop);
	if (rc) {
		fprintf(stderr, "stuck HALT check=%d\n", rc);
		return 50 + rc;
	}
	rc = class_case(loop);
	if (rc) {
		fprintf(stderr, "refusal rc class check=%d\nlog:\n%s", rc, logbuf);
		return 30 + rc;
	}
	wl_event_loop_destroy(loop);
	puts("session HALT refusal: retry timer and synchronous destroy both retain guest RAM until success; refusal counters, STUCK line and rc class PASS");
	return 0;
}
