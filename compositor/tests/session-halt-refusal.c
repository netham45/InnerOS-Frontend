/* PS5 HALT refusal must keep the guest pages and donation owned until a
 * subsequent HALT succeeds; process_exit is never a safe recovery path. */
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <wayland-server-core.h>
#include <wlr/util/log.h>

#include "../src/session.h"

#ifndef PS5WL_PS5
#error This test exercises the PS5 RAMMAP HALT refusal path
#endif

static int done_count, halt_calls, returned_ram, detached, refusals;
static unsigned halt_budget;
static int refuse_errno;
void _wlr_log(enum wlr_log_importance importance, const char *fmt, ...) {
	(void)importance;
	(void)fmt;
}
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
		.poll_ms = 10, .power_off_timeout_ms = 20, .halt_timeout_ms = 30,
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
	wl_event_loop_destroy(loop);
	puts("session HALT refusal: retry timer and synchronous destroy both retain guest RAM until success PASS");
	return 0;
}
