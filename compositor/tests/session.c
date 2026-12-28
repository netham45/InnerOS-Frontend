/* Guest session state machine (src/session.c) against a fake guest. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wlr/util/log.h>

#include "../src/session.h"

static int failures;
#define CHECK(cond, what) do { if (!(cond)) { fprintf(stderr, "FAIL %s (line %d)\n", what, __LINE__); failures++; } } while (0)

struct fake {
	char calls[256];
	int attach_rc, donate_rc, boot_rc, power_rc, halt_rc, ram_return_rc, detach_rc;
	int stop_after_polls;       /* guest_state() returns STOPPED from this poll on; < 0 = never */
	int polls;
	int state_error;            /* guest_state() fails with this when nonzero */
	unsigned halt_timeout;
	bool done_called;
	int done_count;
	bool done_clean;
};

static void note(struct fake *f, const char *what) {
	strncat(f->calls, what, sizeof(f->calls) - strlen(f->calls) - 1);
	strncat(f->calls, ",", sizeof(f->calls) - strlen(f->calls) - 1);
}

static int f_attach(void *c) { note(c, "attach"); return ((struct fake *)c)->attach_rc; }
static int f_donate(void *c) { note(c, "donate"); return ((struct fake *)c)->donate_rc; }
static int f_boot(void *c) { note(c, "boot"); return ((struct fake *)c)->boot_rc; }
static int f_power(void *c) { note(c, "power"); return ((struct fake *)c)->power_rc; }
static int f_ram_return(void *c) { note(c, "ramret"); return ((struct fake *)c)->ram_return_rc; }
static int f_detach(void *c) { note(c, "detach"); return ((struct fake *)c)->detach_rc; }
static int f_halt(void *c, unsigned timeout) {
	struct fake *f = c;

	f->halt_timeout = timeout;
	note(c, "halt");
	return f->halt_rc;
}
static int f_state(void *c) {
	struct fake *f = c;

	f->polls++;
	if (f->state_error) {
		return f->state_error;
	}
	return f->stop_after_polls >= 0 && f->polls >= f->stop_after_polls ? PS5WL_GUEST_STOPPED : PS5WL_GUEST_RUNNING;
}

static void done(void *data, bool clean) {
	struct fake *f = data;

	f->done_called = true;
	f->done_count++;
	f->done_clean = clean;
}

static struct ps5wl_session_ops ops_for(struct fake *f, bool donate, bool power) {
	struct ps5wl_session_ops ops = {
		.ctx = f, .name = "fake",
		.attach = f_attach, .boot = f_boot, .guest_state = f_state, .halt = f_halt, .detach = f_detach,
		.donate_ram = donate ? f_donate : NULL, .power_button = power ? f_power : NULL,
		.ram_return = donate ? f_ram_return : NULL,
	};

	return ops;
}

static void run_until_done(struct wl_event_loop *loop, struct fake *f, int max_ms) {
	struct timespec t0, now;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	while (!f->done_called) {
		wl_event_loop_dispatch(loop, 10);
		clock_gettime(CLOCK_MONOTONIC, &now);
		if ((now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000 > max_ms) {
			break;
		}
	}
}

static const struct ps5wl_session_config fast = { .poll_ms = 10, .halt_timeout_ms = 1234 };

int main(void) {
	struct wl_event_loop *loop = wl_event_loop_create();
	struct fake f;
	struct ps5wl_session_ops ops;
	struct ps5wl_session *s;

	wlr_log_init(WLR_SILENT, NULL);

	/* Orderly quit: start, power button, the guest stops after 3 polls, then HALT, RAM_RETURN, DETACH. */
	memset(&f, 0, sizeof(f)); f.stop_after_polls = 3;
	ops = ops_for(&f, true, true);
	s = ps5wl_session_create(loop, &ops, &fast, done, &f);
	CHECK(s != NULL, "create");
	CHECK(ps5wl_session_state(s) == PS5WL_SESSION_IDLE, "idle before start");
	CHECK(ps5wl_session_start(s) == 0, "start");
	CHECK(strcmp(f.calls, "attach,donate,boot,") == 0, "start order");
	CHECK(ps5wl_session_state(s) == PS5WL_SESSION_RUNNING, "running");
	CHECK(ps5wl_session_start(s) == -EALREADY, "second start refused");
	ps5wl_session_quit(s, false);
	CHECK(ps5wl_session_state(s) == PS5WL_SESSION_POWERING_OFF, "powering off");
	/* The guest still owns pointer/keyboard/pad while it shuts down (its own dialog, or an ignored power button). */
	CHECK(ps5wl_session_guest_alive(ps5wl_session_state(s)), "powering off: guest still gets input");
	ps5wl_session_quit(s, false);   /* a second unforced request is another press of the button, nothing more */
	CHECK(!f.done_called && ps5wl_session_state(s) == PS5WL_SESSION_POWERING_OFF, "not done before the guest stops");
	run_until_done(loop, &f, 3000);
	CHECK(f.done_called && f.done_count == 1 && f.done_clean, "done once, clean");
	CHECK(strcmp(f.calls, "attach,donate,boot,power,power,halt,ramret,detach,") == 0, "orderly teardown order");
	CHECK(f.polls >= 3 && f.polls <= 4, "polled until stopped");
	CHECK(f.halt_timeout == 1234, "halt bound passed");
	CHECK(ps5wl_session_state(s) == PS5WL_SESSION_DONE, "state done");
	ps5wl_session_quit(s, true);    /* ignored after DONE */
	CHECK(f.done_count == 1, "no second done");
	ps5wl_session_destroy(s);
	CHECK(strcmp(f.calls, "attach,donate,boot,power,power,halt,ramret,detach,") == 0, "destroy after done runs nothing");

	/* The guest can stay at an OS shutdown dialog indefinitely: Quit does not force it off. */
	memset(&f, 0, sizeof(f)); f.stop_after_polls = -1;
	ops = ops_for(&f, false, true);
	s = ps5wl_session_create(loop, &ops, &fast, done, &f);
	CHECK(ps5wl_session_start(s) == 0, "start 2");
	ps5wl_session_quit(s, false);
	run_until_done(loop, &f, 550); /* formerly the 400 ms poweroff deadline */
	CHECK(!f.done_called && ps5wl_session_state(s) == PS5WL_SESSION_POWERING_OFF,
		"no automatic HALT while guest awaits user decision");
	CHECK(strcmp(f.calls, "attach,boot,power,") == 0 && f.polls >= 10, "keeps polling without touching guest");
	ps5wl_session_quit(s, true);
	CHECK(f.done_called && strcmp(f.calls, "attach,boot,power,halt,detach,") == 0, "explicit Force off HALTs");
	ps5wl_session_destroy(s);

	/* Graceful quit can be escalated while powering off. */
	memset(&f, 0, sizeof(f)); f.stop_after_polls = -1;
	ops = ops_for(&f, false, true);
	s = ps5wl_session_create(loop, &ops, &fast, done, &f);
	CHECK(ps5wl_session_start(s) == 0, "start 3");
	ps5wl_session_quit(s, false);
	CHECK(ps5wl_session_state(s) == PS5WL_SESSION_POWERING_OFF, "first request powers off");
	ps5wl_session_quit(s, true);
	CHECK(f.done_called && f.done_clean, "forced: done at once");
	CHECK(strcmp(f.calls, "attach,boot,power,halt,detach,") == 0, "forced teardown order");
	ps5wl_session_destroy(s);

	/* No virtual keyboard: Shut down never silently forces a HALT. */
	memset(&f, 0, sizeof(f)); f.stop_after_polls = -1;
	ops = ops_for(&f, false, false);
	s = ps5wl_session_create(loop, &ops, &fast, done, &f);
	CHECK(ps5wl_session_start(s) == 0, "start 4");
	ps5wl_session_quit(s, false);
	CHECK(!f.done_called && strcmp(f.calls, "attach,boot,") == 0, "no button: guest stays running");
	ps5wl_session_quit(s, true);
	CHECK(f.done_called && strcmp(f.calls, "attach,boot,halt,detach,") == 0, "no button: explicit Force off");
	ps5wl_session_destroy(s);

	/* A failed power-button request also leaves HALT for explicit Force off. */
	memset(&f, 0, sizeof(f)); f.stop_after_polls = -1; f.power_rc = -ENODEV;
	ops = ops_for(&f, false, true);
	s = ps5wl_session_create(loop, &ops, &fast, done, &f);
	CHECK(ps5wl_session_start(s) == 0, "start 5");
	ps5wl_session_quit(s, false);
	CHECK(!f.done_called && strcmp(f.calls, "attach,boot,power,") == 0, "power failure: still running");
	ps5wl_session_quit(s, true);
	CHECK(f.done_called && strcmp(f.calls, "attach,boot,power,halt,detach,") == 0, "power failure: explicit Force off");
	ps5wl_session_destroy(s);

	/* A transient state read error must not turn the graceful choice into Force off. */
	memset(&f, 0, sizeof(f)); f.stop_after_polls = -1; f.state_error = -EIO;
	ops = ops_for(&f, false, true);
	s = ps5wl_session_create(loop, &ops, &fast, done, &f);
	CHECK(ps5wl_session_start(s) == 0, "start 6");
	ps5wl_session_quit(s, false);
	run_until_done(loop, &f, 80);
	CHECK(!f.done_called && strcmp(f.calls, "attach,boot,power,") == 0,
		"guest_state failure leaves guest running");
	ps5wl_session_quit(s, true);
	CHECK(f.done_called && strcmp(f.calls, "attach,boot,power,halt,detach,") == 0,
		"guest_state failure still allows explicit Force off");
	ps5wl_session_destroy(s);

	/* A booted guest can power off without an operator or a power-button event. */
	memset(&f, 0, sizeof(f)); f.stop_after_polls = 1;
	ops = ops_for(&f, true, true);
	struct ps5wl_session_result result;
	struct ps5wl_session_config watch = fast;
	watch.result = &result;
	s = ps5wl_session_create(loop, &ops, &watch, done, &f);
	CHECK(ps5wl_session_start(s) == 0, "start for guest poweroff");
	ps5wl_session_watch(s);
	run_until_done(loop, &f, 1000);
	CHECK(f.done_count == 1 && f.done_clean && result.halt_errno == 0 &&
		strcmp(result.reason, "guest_poweroff") == 0, "RUNNING poll reports guest poweroff");
	CHECK(strcmp(f.calls, "attach,donate,boot,halt,ramret,detach,") == 0,
		"guest poweroff still HALTs, returns memory and detaches");
	ps5wl_session_destroy(s);

	/* A failing teardown op makes the result unclean but the remaining ops still run. */
	memset(&f, 0, sizeof(f)); f.stop_after_polls = 1; f.halt_rc = -ETIMEDOUT;
	ops = ops_for(&f, true, true);
	s = ps5wl_session_create(loop, &ops, &watch, done, &f);
	CHECK(ps5wl_session_start(s) == 0, "start 7");
	ps5wl_session_quit(s, false);
	run_until_done(loop, &f, 3000);
	CHECK(f.done_called && !f.done_clean, "halt failure: unclean");
	CHECK(strcmp(f.calls, "attach,donate,boot,power,halt,ramret,detach,") == 0, "halt failure: ram_return and detach still run");
	CHECK(!result.clean && result.halt_errno == ETIMEDOUT, "result records positive HALT errno");
	ps5wl_session_destroy(s);

	/* Attach failure: nothing to undo. */
	memset(&f, 0, sizeof(f)); f.attach_rc = -EBUSY;
	ops = ops_for(&f, true, true);
	s = ps5wl_session_create(loop, &ops, &fast, done, &f);
	CHECK(ps5wl_session_start(s) == -EBUSY, "attach failure code");
	CHECK(strcmp(f.calls, "attach,") == 0, "attach failure: no teardown ops");
	CHECK(ps5wl_session_state(s) == PS5WL_SESSION_IDLE, "attach failure: idle");
	ps5wl_session_destroy(s);

	/* Donation failure rolls back HALT + DETACH (no RAM to return). */
	memset(&f, 0, sizeof(f)); f.donate_rc = -ENOMEM;
	ops = ops_for(&f, true, true);
	s = ps5wl_session_create(loop, &ops, &fast, done, &f);
	CHECK(ps5wl_session_start(s) == -ENOMEM, "donate failure code");
	CHECK(strcmp(f.calls, "attach,donate,halt,detach,") == 0, "donate failure rollback");
	CHECK(!f.done_called, "start failure does not call done");
	ps5wl_session_destroy(s);

	/* Boot failure rolls back RAM_RETURN too. */
	memset(&f, 0, sizeof(f)); f.boot_rc = -EIO;
	ops = ops_for(&f, true, true);
	s = ps5wl_session_create(loop, &ops, &fast, done, &f);
	CHECK(ps5wl_session_start(s) == -EIO, "boot failure code");
	CHECK(strcmp(f.calls, "attach,donate,boot,halt,ramret,detach,") == 0, "boot failure rollback");
	CHECK(ps5wl_session_state(s) == PS5WL_SESSION_IDLE, "boot failure: idle");
	ps5wl_session_destroy(s);

	/* Quit on a session that never started: done at the next loop turn, no ops. */
	memset(&f, 0, sizeof(f));
	ops = ops_for(&f, false, true);
	s = ps5wl_session_create(loop, &ops, &fast, done, &f);
	ps5wl_session_quit(s, false);
	CHECK(!f.done_called, "idle quit is deferred to the loop");
	run_until_done(loop, &f, 1000);
	CHECK(f.done_called && f.done_clean && f.calls[0] == '\0', "idle quit: done, no ops");
	ps5wl_session_destroy(s);

	/* Destroying a live session never leaves the guest running. */
	memset(&f, 0, sizeof(f)); f.stop_after_polls = -1;
	ops = ops_for(&f, true, true);
	s = ps5wl_session_create(loop, &ops, &fast, done, &f);
	CHECK(ps5wl_session_start(s) == 0, "start 8");
	ps5wl_session_destroy(s);
	CHECK(strcmp(f.calls, "attach,donate,boot,halt,ramret,detach,") == 0, "destroy halts and detaches");

	/* A table missing a required op is refused. */
	memset(&f, 0, sizeof(f));
	ops = ops_for(&f, false, false);
	ops.halt = NULL;
	CHECK(ps5wl_session_create(loop, &ops, &fast, done, &f) == NULL, "missing halt op refused");

	wl_event_loop_destroy(loop);
	if (failures) {
		fprintf(stderr, "%d failures\n", failures);
		return 1;
	}
	puts("session: all checks passed");
	return 0;
}
