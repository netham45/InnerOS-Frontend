/* Native HALT refusal must leave the BINDed core and donation owned until
 * the process-exit handler runs. Compile src/session.c with -DPS5WL_PS5. */
#include <errno.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdio.h>
#include <wayland-server-core.h>
#include <wlr/util/log.h>

#include "../src/session.h"

#ifndef PS5WL_PS5
#error This test exercises the PS5 process-exit refusal path
#endif

static jmp_buf exiting;
static int exited, exit_status, done_count, halt_calls, returned_ram, detached;
static unsigned halt_budget;
static int halt_result;
void _wlr_log(enum wlr_log_importance importance, const char *fmt, ...) {
	(void)importance;
	(void)fmt;
}

_Noreturn void ps5_process_exit(int status) {
	exited++;
	exit_status = status;
	longjmp(exiting, 1);
}
static int attach(void *ctx) { (void)ctx; return 0; }
static int donate(void *ctx) { (void)ctx; return 0; }
static int boot(void *ctx) { (void)ctx; return 0; }
static int halt_core(void *ctx, unsigned ms) {
	(void)ctx;
	halt_calls++;
	halt_budget = ms;
	return halt_result;
}
static int return_ram(void *ctx) { (void)ctx; returned_ram++; return 0; }
static int detach(void *ctx) { (void)ctx; detached++; return 0; }
static int guest_state(void *ctx) { (void)ctx; return PS5WL_GUEST_RUNNING; }
static void finished(void *ctx, bool clean) {
	(void)ctx;
	if (clean) done_count++;
}

static int check_case(struct wl_event_loop *loop, int halt_rc) {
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
	exited = exit_status = done_count = halt_calls = returned_ram = detached = 0;
	halt_result = halt_rc;
	if (setjmp(exiting) == 0) {
		/* No power button: quit proceeds directly to HALT. */
		ps5wl_session_quit(session, true);
		if (halt_rc != 0) return 2; /* refusal must request native exit */
	} else if (halt_rc == 0) {
		return 3; /* successful HALT must not exit early */
	}
	if (halt_calls != 1 || halt_budget != config.halt_timeout_ms) return 4;
	if (halt_rc != 0) {
		/* Do not destroy this owner: the real process is exiting now. */
		if (exited != 1 || exit_status != 1 || done_count || returned_ram || detached ||
			ps5wl_session_state(session) == PS5WL_SESSION_DONE) return 5;
	} else {
		if (exited || done_count != 1 || returned_ram != 1 || detached != 1 ||
			ps5wl_session_state(session) != PS5WL_SESSION_DONE) return 6;
		ps5wl_session_destroy(session);
	}
	return 0;
}

int main(void) {
	/* The fake logger above keeps this test independent of wlroots binaries. */
	struct wl_event_loop *loop = wl_event_loop_create();
	if (!loop) return 1;
	const int results[] = { 0, -EBUSY, -ETIMEDOUT };
	for (unsigned i = 0; i < sizeof(results) / sizeof(results[0]); i++) {
		int rc = check_case(loop, results[i]);
		if (rc) {
			fprintf(stderr, "HALT rc=%d check=%d\n", results[i], rc);
			return rc;
		}
	}
	wl_event_loop_destroy(loop);
	puts("session HALT refusal: all cases passed");
	return 0;
}
