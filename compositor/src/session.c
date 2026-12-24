/* Every path by which compositor teardown/exit can refuse or wait, and how each ends.
 * COMPLETES = ends by itself once the core's HALT returns 0. BOUNDED+LOGGED = ends or escalates
 * after a fixed bound and says so in the log. RETAINED BY DESIGN = refuses (or waits) until HALT 0 on
 * purpose: guest pages are still mapped by gpud or owned by the core, releasing them is memory
 * corruption. Every retry is logged, never silent.
 *
 * HALT has one last resort: after 20 s of refusals config.halt_stuck ends the process. The core's
 * process_exit handler then runs the same HALT until it is complete, before the kernel frees the
 * guest's memory. gpud's threads are gone by then, so that HALT needs no answer from gpud.
 *
 *  1. ps5_safety_wait_boot_halt (backend/ps5/safety.c, called by ps5_halt and ps5_safety_phase_end):
 *     waits with no bound while boot_abort_state == 1, i.e. while the BOOT watchdog's own HALT loop
 *     (ps5wl_session_halt_boot_once every 100 ms, forever, "ps5wl WATCHDOG BOOT HALT rc=..; retaining
 *     donor, retrying" every 10th try) has not returned 0. RETAINED BY DESIGN; COMPLETES when that
 *     HALT returns 0.
 *  2. HALT budget exhausted (ps5_halt, 12 s = defaults.halt_timeout_ms on PS5): ps5_halt returns
 *     -EBUSY after logging "HALT budget exhausted after n attempts". The core's log ring is drained
 *     (ps5wl_session_halt_drain) before the first attempt, after every failed attempt and when the
 *     budget ends, so the core's own "teardown refused" lines reach the log. BOUNDED+LOGGED per
 *     round; teardown() then retains ownership and the round repeats (3 and 7) until HALT 0 or, after
 *     20 s, halt_stuck. Logged as "HALT refused n=.. after .. s" on the first round, every 10th round,
 *     and once as "HALT STUCK after 20 s".
 *  3. Non-retryable HALT rc (anything but 0, -EBUSY, -ETIMEDOUT): ps5_halt returns it at once.
 *     teardown() treats every rc < 0 as a refusal under PS5WL_PS5 (no RAM_RETURN or DETACH with live
 *     guest pages); each refusal logs its rc class. Same retry, counters and last resort as 2.
 *  5. ram_return -EBUSY (ps5_ram_return -> ps5wl_donation_return): the core still owns the RAM, so
 *     the donation stays retained; teardown() logs "RAM_RETURN failed" and finishes with errors
 *     (the session is done, there is no retry because HALT already succeeded). The RAM is reclaimed
 *     only by the native app exit. RETAINED BY DESIGN, logged once per teardown.
 *  6. ps5_detach diagnostics-worker join failure (ps5wl_session_diag_stop in ps5_detach): the join
 *     itself has no timeout (the worker only finishes an in-flight tick, whose core ctl fails fast
 *     after HALT; 30 s safety grace armed) and fails only on a pthread error. That rc is returned,
 *     teardown() logs "DETACH failed" and finishes with errors; DETACH is never run while the
 *     worker may still touch the core. BOUNDED+LOGGED, no retry.
 *  7. ps5wl_session_destroy retry loop (display loop already gone, so no timer): while teardown()
 *     returns -EBUSY it sleeps 1 s and tries again, re-arming the safety grace each time. Same as
 *     finish()'s 1 s re-arm timer in the live loop, with the same last resort (COMPLETES at HALT 0).
 *  8. stop_gpu_daemon (ps5wl.c), after teardown() finished the session: ps5wl_gpud_stop(5000)
 *     answering -EBUSY or a drain error is retried every second; after ten attempts it calls
 *     ps5_process_exit(1) so the native app exit reclaims what gpud still maps. BOUNDED+LOGGED
 *     (about 60 s). The core is already HALTed and its RAMMAP windows revoked, so this exit revokes
 *     nothing under a running guest.
 */
#include "session.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wlr/util/log.h>

#ifdef PS5WL_PS5
extern void ps5_safety_grace(unsigned timeout_ms) __attribute__((weak));
/* Test seams (weak symbols like ps5_safety_grace; production defines neither): the clock of the refusal
 * counters (default CLOCK_MONOTONIC) and the delay between refused HALT rounds (default 1000 ms). */
extern uint64_t ps5wl_session_halt_clock_ms(void) __attribute__((weak));
extern unsigned ps5wl_session_halt_retry_ms(void) __attribute__((weak));
#define HALT_STUCK_S 20u
static unsigned halt_retry_ms(void) {
	return ps5wl_session_halt_retry_ms != NULL ? ps5wl_session_halt_retry_ms() : 1000;
}
#endif

struct ps5wl_session {
	struct wl_event_loop *loop;
	struct ps5wl_session_ops ops;
	struct ps5wl_session_config config;
	ps5wl_session_done_fn done;
	void *data;
	enum ps5wl_session_state state;
	bool attached;
	bool donated;
	bool booted;
	struct ps5wl_session_result result;
	atomic_int *state_mirror;           /* config.state_mirror */
#ifdef PS5WL_PS5
	struct wl_event_source *halt_retry; /* retry EBUSY with guest pages intact */
	unsigned halt_refusals;             /* consecutive refused HALT rounds */
	uint64_t halt_first_refusal_ms;     /* clock at the first of them */
	bool halt_stuck_logged;             /* "HALT STUCK" is logged once */
#endif
	struct wl_event_source *poll;       /* guest_state() poll */
	struct wl_event_source *start_quit; /* deferred teardown for a quit requested outside an event callback */
};

static const struct ps5wl_session_config defaults = {
	.poll_ms = 250,
#ifdef PS5WL_PS5
	.halt_timeout_ms = 12000, /* core's RAMMAP barrier alone may need 5 s */
#else
	.halt_timeout_ms = 3000,
#endif
};

/* The state is written on the thread that runs the session's loop and read by others (ps5wl_session_state, the mirror). */
static void set_state(struct ps5wl_session *s, enum ps5wl_session_state state) {
	__atomic_store_n(&s->state, state, __ATOMIC_RELEASE);
	if (s->state_mirror != NULL)
		atomic_store_explicit(s->state_mirror, (int)state, memory_order_release);
	if (s->config.state_changed != NULL)
		s->config.state_changed(s->config.state_data, state);
}

static void publish_result(struct ps5wl_session *s, bool clean) {
	s->result.clean = clean;
	if (s->config.result != NULL)
		*s->config.result = s->result;
}

static void stop_timers(struct ps5wl_session *s) {
	if (s->poll != NULL) {
		wl_event_source_remove(s->poll);
		s->poll = NULL;
	}
	if (s->start_quit != NULL) {
		wl_event_source_remove(s->start_quit);
		s->start_quit = NULL;
	}
#ifdef PS5WL_PS5
	if (s->halt_retry != NULL) {
		wl_event_source_remove(s->halt_retry);
		s->halt_retry = NULL;
	}
#endif
}

#ifdef PS5WL_PS5
static uint64_t halt_clock_ms(void) {
	struct timespec ts;

	if (ps5wl_session_halt_clock_ms != NULL)
		return ps5wl_session_halt_clock_ms();
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* One refused HALT round (ps5_halt returned rc < 0: its 12 s budget ended with -EBUSY, or the core
 * answered something other than EBUSY/ETIMEDOUT and ps5_halt gave up at once). Every such rc is a
 * refusal: guest pages stay owned and the next round retries. Log the first round, every 10th, and
 * once when the core has refused for 20 s, where halt_stuck ends the process: the wait for HALT moves
 * into the core's process_exit handler, which does not depend on gpud. */
static void halt_refused(struct ps5wl_session *s, int rc) {
	const uint64_t now = halt_clock_ms();
	if (s->halt_refusals++ == 0)
		s->halt_first_refusal_ms = now;
	const unsigned seconds = (unsigned)((now - s->halt_first_refusal_ms) / 1000);
	if (s->halt_refusals == 1 || s->halt_refusals % 10 == 0)
		wlr_log(WLR_ERROR, "session: HALT refused n=%u after %u s rc=%d (%s)", s->halt_refusals, seconds, rc,
			rc == -EBUSY || rc == -ETIMEDOUT ? "retryable: budget exhausted" : "non-retryable rc from the core, still a refusal");
	if (!s->halt_stuck_logged && seconds >= HALT_STUCK_S) {
		s->halt_stuck_logged = true;
		wlr_log(WLR_ERROR, "session: HALT STUCK after %u s: the core still refuses (see the core: teardown refused lines above); %s", HALT_STUCK_S,
			s->config.halt_stuck != NULL ? "ending the process, its exit handler finishes the HALT" : "retaining ownership");
		if (s->config.halt_stuck != NULL) {
			publish_result(s, false);
			s->config.halt_stuck(s->config.state_data);
		}
	}
}

#endif
/* Return 1 for clean teardown, 0 for other teardown errors, -EBUSY if the
 * core still owns the guest. No later op may run after a refused HALT. */
static int teardown(struct ps5wl_session *s) {
	bool clean = true;
	int rc;

	stop_timers(s);
	if (s->attached) {
		wlr_log(WLR_INFO, "session: HALT begin timeout_ms=%u", s->config.halt_timeout_ms);
		rc = s->ops.halt(s->ops.ctx, s->config.halt_timeout_ms);
		s->result.halt_errno = rc < 0 ? -rc : 0;
		wlr_log(rc < 0 ? WLR_ERROR : WLR_INFO, "session: HALT end rc=%d", rc);
		if (rc < 0) {
			wlr_log(WLR_ERROR, "session: HALT failed rc=%d", rc);
#ifdef PS5WL_PS5
			halt_refused(s, rc);
			wlr_log(WLR_ERROR, "session: refusing RAM_RETURN/DETACH with live guest pages; retaining ownership for a later HALT");
			return -EBUSY;
#else
			/* Non-native sessions keep their existing best-effort cleanup. */
			clean = false;
#endif
		}
#ifdef PS5WL_PS5
		else if (s->halt_refusals) {
			wlr_log(WLR_INFO, "session: HALT succeeded after %u refused rounds (%u s)",
				s->halt_refusals, (unsigned)((halt_clock_ms() - s->halt_first_refusal_ms) / 1000));
			s->halt_refusals = 0;
			s->halt_stuck_logged = false;
		}
#endif
	}
	if (s->donated) {
		if (s->ops.ram_return != NULL) {
			rc = s->ops.ram_return(s->ops.ctx);
			if (rc < 0) {
				wlr_log(WLR_ERROR, "session: RAM_RETURN failed: %d", rc);
				clean = false;
			}
		}
		s->donated = false;
	}
	if (s->attached) {
		rc = s->ops.detach(s->ops.ctx);
		if (rc < 0) {
			wlr_log(WLR_ERROR, "session: DETACH failed: %d", rc);
			clean = false;
		}
		s->attached = false;
	}
	s->booted = false;
	return clean ? 1 : 0;
}

#ifdef PS5WL_PS5
static void finish(struct ps5wl_session *s);
static int halt_retry_tick(void *data)
{
	finish(data);
	return 0;
}
#endif
static void finish(struct ps5wl_session *s) {
	int result = teardown(s);
	if (result < 0) {
#ifdef PS5WL_PS5
		/* An in-flight vrend submit can outlive the core's 5 s barrier.
		 * The next HALT re-requests quiesce; never tear down gpud/VideoOut
		 * or return donated memory while the guest pages remain mapped. */
		s->halt_retry = wl_event_loop_add_timer(s->loop, halt_retry_tick, s);
		if (s->halt_retry)
			wl_event_source_timer_update(s->halt_retry, (int)halt_retry_ms());
#endif
		return;
	}

	set_state(s, PS5WL_SESSION_DONE);
	bool clean = result != 0 && s->result.clean;
	publish_result(s, clean);
	wlr_log(WLR_INFO, "session: done, %s", clean ? "clean" : "with errors");
	if (s->done != NULL) {
		s->done(s->data, clean);
	}
}

static void begin_stop(struct ps5wl_session *s, const char *reason, bool clean) {
	s->result.reason = reason;
	s->result.clean = clean;
	set_state(s, PS5WL_SESSION_STOPPING);
	finish(s);
}

static bool arm_poll(struct ps5wl_session *s);

static int on_poll(void *data) {
	struct ps5wl_session *s = data;
	int state = s->ops.guest_state(s->ops.ctx);

	if (state == PS5WL_GUEST_STOPPED || state == PS5WL_GUEST_FAILED) {
		const bool requested = s->state == PS5WL_SESSION_POWERING_OFF;
		wlr_log(state == PS5WL_GUEST_FAILED ? WLR_ERROR : WLR_INFO,
			"session: guest stopped %s", requested ? "after the power button" : "on its own");
		begin_stop(s, state == PS5WL_GUEST_FAILED ? "guest_failed" :
			requested ? "shutdown" : "guest_poweroff", state != PS5WL_GUEST_FAILED);
		return 0;
	}
	if (state < 0) {
		wlr_log(WLR_ERROR, "session: guest_state failed: %d; keep waiting or choose Force off", state);
		if (!arm_poll(s))
			wlr_log(WLR_ERROR, "session: guest poll unavailable; use Force off to HALT");
		return 0;
	}
	if (!arm_poll(s))
		wlr_log(WLR_ERROR, "session: guest poll unavailable; use Force off to HALT");
	return 0;
}

static bool arm_poll(struct ps5wl_session *s) {
	if (s->poll == NULL)
		s->poll = wl_event_loop_add_timer(s->loop, on_poll, s);
	return s->poll != NULL && wl_event_source_timer_update(s->poll, s->config.poll_ms) == 0;
}

void ps5wl_session_watch(struct ps5wl_session *s) {
	if (s->state == PS5WL_SESSION_RUNNING && !arm_poll(s))
		wlr_log(WLR_ERROR, "session: guest watch timer unavailable; use Force off to HALT");
}

static void on_idle_quit(void *data) {
	struct ps5wl_session *s = data;

	s->start_quit = NULL;       /* an idle source is freed by the loop once it has run */
	begin_stop(s, "not_started", true);
}

struct ps5wl_session *ps5wl_session_create(struct wl_event_loop *loop, const struct ps5wl_session_ops *ops,
		const struct ps5wl_session_config *config, ps5wl_session_done_fn done, void *data) {
	struct ps5wl_session *s;

	if (loop == NULL || ops == NULL || ops->attach == NULL || ops->boot == NULL || ops->guest_state == NULL ||
			ops->halt == NULL || ops->detach == NULL) {
		return NULL;
	}
	s = calloc(1, sizeof(*s));
	if (s == NULL) {
		return NULL;
	}
	s->loop = loop;
	s->ops = *ops;
	s->config = config != NULL ? *config : defaults;
	if (s->config.poll_ms == 0) {
		s->config.poll_ms = defaults.poll_ms;
	}
	if (s->config.halt_timeout_ms == 0) {
		s->config.halt_timeout_ms = defaults.halt_timeout_ms;
	}
	s->state_mirror = s->config.state_mirror;
	s->done = done;
	s->data = data;
	set_state(s, PS5WL_SESSION_IDLE);
	s->result.reason = "startup_error";
	return s;
}

void ps5wl_session_destroy(struct ps5wl_session *s) {
	if (s == NULL) {
		return;
	}
	stop_timers(s);
	bool clean = false;
	if (s->state != PS5WL_SESSION_DONE && (s->attached || s->donated || s->booted)) {
#ifdef PS5WL_PS5
		/* The display loop has already stopped: there is no timer to retry
		 * from. Keep the bound process alive (sleeping between attempts)
		 * until the core reports HALT 0; never release live guest pages. */
		int rc;
		while ((rc = teardown(s)) < 0) {
			if (ps5_safety_grace)
				ps5_safety_grace(s->config.halt_timeout_ms + 3000);
			const unsigned retry_ms = halt_retry_ms();
			const struct timespec retry = {.tv_sec = retry_ms / 1000, .tv_nsec = (long)(retry_ms % 1000) * 1000000};
			nanosleep(&retry, NULL);
		}
		clean = rc != 0;
#else
		clean = teardown(s) > 0;
#endif
	}
	if (s->state != PS5WL_SESSION_DONE)
		publish_result(s, clean && s->result.clean);
	free(s);
}

int ps5wl_session_start(struct ps5wl_session *s) {
	int rc;

	if (s->state != PS5WL_SESSION_IDLE || s->attached) {
		return -EALREADY;
	}
	rc = s->ops.attach(s->ops.ctx);
	if (rc < 0) {
		wlr_log(WLR_ERROR, "session: attach failed: %d", rc);
		return rc;
	}
	s->attached = true;
	if (s->ops.donate_ram != NULL) {
		rc = s->ops.donate_ram(s->ops.ctx);
		if (rc < 0) {
			wlr_log(WLR_ERROR, "session: RAM donation failed: %d", rc);
			(void)teardown(s);
			return rc;
		}
		s->donated = true;
	}
	rc = s->ops.boot(s->ops.ctx);
	if (rc < 0) {
		wlr_log(WLR_ERROR, "session: boot failed: %d", rc);
		(void)teardown(s);
		return rc;
	}
	s->booted = true;
	set_state(s, PS5WL_SESSION_RUNNING);
	wlr_log(WLR_INFO, "session: guest booted (%s)", s->ops.name != NULL ? s->ops.name : "ops");
	s->result = (struct ps5wl_session_result){ .reason = "event_loop_exit", .clean = true };
	return 0;
}

void ps5wl_session_quit(struct ps5wl_session *s, bool force) {
	int rc;

	switch (s->state) {
	case PS5WL_SESSION_DONE:
	case PS5WL_SESSION_STOPPING:
		return;
	case PS5WL_SESSION_IDLE:
		if (s->start_quit == NULL) {        /* nothing is attached: done at the next loop turn, so the caller never re-enters */
			s->start_quit = wl_event_loop_add_idle(s->loop, on_idle_quit, s);
			if (s->start_quit == NULL) {
				begin_stop(s, "not_started", true);
			}
		}
		return;
	case PS5WL_SESSION_POWERING_OFF:
		if (force) {
			wlr_log(WLR_INFO, "session: forced quit");
			begin_stop(s, "forced", true);
		}
		return;
	case PS5WL_SESSION_RUNNING:
		break;
	}

	if (force) {
		wlr_log(WLR_INFO, "session: forced quit");
		begin_stop(s, "forced", true);
		return;
	}
	if (s->ops.power_button == NULL) {
		wlr_log(WLR_ERROR, "session: no guest power button available; use Force off to HALT");
		return;
	}
	rc = s->ops.power_button(s->ops.ctx);
	if (rc < 0) {
		wlr_log(WLR_ERROR, "session: power button failed: %d; use Force off to HALT", rc);
		return;
	}
	set_state(s, PS5WL_SESSION_POWERING_OFF);
	if (!arm_poll(s))
		wlr_log(WLR_ERROR, "session: guest poll unavailable; use Force off to HALT");
	wlr_log(WLR_INFO, "session: power button sent; waiting for the guest (Force off remains available)");
}

enum ps5wl_session_state ps5wl_session_state(const struct ps5wl_session *s) {
	return __atomic_load_n(&s->state, __ATOMIC_ACQUIRE);
}
