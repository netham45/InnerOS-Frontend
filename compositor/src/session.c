#include "session.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wlr/util/log.h>

#ifdef PS5WL_PS5
/* A refused RAMMAP quiesce keeps live guest pages mapped in gpud. The
 * compositor must retry HALT rather than forcing process_exit to revoke
 * mappings underneath still-running GPU workers. */
extern void ps5_safety_grace(unsigned timeout_ms) __attribute__((weak));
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
#ifdef PS5WL_PS5
	bool startup_in_progress; /* BOOT worker still owns session; defer native exit */
	struct wl_event_source *halt_retry; /* retry EBUSY with guest pages intact */
#endif
	struct wl_event_source *poll;       /* guest_state() poll while powering off */
	struct wl_event_source *deadline;   /* end of the wait for the guest's own poweroff */
	struct wl_event_source *start_quit; /* deferred teardown for a quit requested outside an event callback */
};

static const struct ps5wl_session_config defaults = {
	.poll_ms = 250,
	.power_off_timeout_ms = 60000,
#ifdef PS5WL_PS5
	.halt_timeout_ms = 12000, /* core's RAMMAP barrier alone may need 5 s */
#else
	.halt_timeout_ms = 3000,
#endif
};

static void stop_timers(struct ps5wl_session *s) {
	if (s->poll != NULL) {
		wl_event_source_remove(s->poll);
		s->poll = NULL;
	}
	if (s->deadline != NULL) {
		wl_event_source_remove(s->deadline);
		s->deadline = NULL;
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

/* Return 1 for clean teardown, 0 for other teardown errors, -EBUSY if the
 * core still owns the guest. No later op may run after a refused HALT. */
static int teardown(struct ps5wl_session *s) {
	bool clean = true;
	int rc;

	stop_timers(s);
	if (s->attached) {
		wlr_log(WLR_INFO, "session: HALT begin timeout_ms=%u", s->config.halt_timeout_ms);
		rc = s->ops.halt(s->ops.ctx, s->config.halt_timeout_ms);
		wlr_log(rc < 0 ? WLR_ERROR : WLR_INFO, "session: HALT end rc=%d", rc);
		if (rc < 0) {
			wlr_log(WLR_ERROR, "session: HALT failed rc=%d", rc);
#ifdef PS5WL_PS5
			wlr_log(WLR_ERROR, "session: refusing RAM_RETURN/DETACH/process-exit with live guest pages; retaining ownership for a later HALT");
			return -EBUSY;
#else
			/* Non-native sessions keep their existing best-effort cleanup. */
			clean = false;
#endif
		}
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
			wl_event_source_timer_update(s->halt_retry, 1000);
#endif
		return;
	}

	s->state = PS5WL_SESSION_DONE;
	wlr_log(WLR_INFO, "session: done, %s", result ? "clean" : "with teardown errors");
	if (s->done != NULL) {
		s->done(s->data, result != 0);
	}
}

static int on_poll(void *data) {
	struct ps5wl_session *s = data;
	int state = s->ops.guest_state(s->ops.ctx);

	if (state == PS5WL_GUEST_STOPPED) {
		wlr_log(WLR_INFO, "session: guest stopped after the power button");
		finish(s);
		return 0;
	}
	if (state < 0) {
		wlr_log(WLR_ERROR, "session: guest_state failed: %d; ending the session", state);
		finish(s);
		return 0;
	}
	wl_event_source_timer_update(s->poll, s->config.poll_ms);
	return 0;
}

static int on_deadline(void *data) {
	struct ps5wl_session *s = data;

	wlr_log(WLR_ERROR, "session: guest still running %u ms after the power button; halting it", s->config.power_off_timeout_ms);
	finish(s);
	return 0;
}

static void on_idle_quit(void *data) {
	struct ps5wl_session *s = data;

	s->start_quit = NULL;       /* an idle source is freed by the loop once it has run */
	finish(s);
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
	if (s->config.power_off_timeout_ms == 0) {
		s->config.power_off_timeout_ms = defaults.power_off_timeout_ms;
	}
	if (s->config.halt_timeout_ms == 0) {
		s->config.halt_timeout_ms = defaults.halt_timeout_ms;
	}
	s->done = done;
	s->data = data;
	s->state = PS5WL_SESSION_IDLE;
	return s;
}

void ps5wl_session_destroy(struct ps5wl_session *s) {
	if (s == NULL) {
		return;
	}
	stop_timers(s);
	if (s->state != PS5WL_SESSION_DONE && (s->attached || s->donated || s->booted)) {
#ifdef PS5WL_PS5
		/* The display loop has already stopped: there is no timer to retry
		 * from. Keep the bound process alive (sleeping between attempts)
		 * until the core reports HALT 0; never release live guest pages. */
		while (teardown(s) < 0) {
			if (ps5_safety_grace)
				ps5_safety_grace(s->config.halt_timeout_ms + 3000);
			const struct timespec retry = {.tv_sec = 1};
			nanosleep(&retry, NULL);
		}
#else
		if (teardown(s) < 0)
			return;
#endif
	}
	free(s);
}

int ps5wl_session_start(struct ps5wl_session *s) {
	int rc;

	if (s->state != PS5WL_SESSION_IDLE || s->attached) {
		return -EALREADY;
	}
#ifdef PS5WL_PS5
	s->startup_in_progress = true;
#endif
	rc = s->ops.attach(s->ops.ctx);
	if (rc < 0) {
		wlr_log(WLR_ERROR, "session: attach failed: %d", rc);
#ifdef PS5WL_PS5
		s->startup_in_progress = false;
#endif
		return rc;
	}
	s->attached = true;
	if (s->ops.donate_ram != NULL) {
		rc = s->ops.donate_ram(s->ops.ctx);
		if (rc < 0) {
			wlr_log(WLR_ERROR, "session: RAM donation failed: %d", rc);
			(void)teardown(s);
#ifdef PS5WL_PS5
			s->startup_in_progress = false;
#endif
			return rc;
		}
		s->donated = true;
	}
	rc = s->ops.boot(s->ops.ctx);
	if (rc < 0) {
		wlr_log(WLR_ERROR, "session: boot failed: %d", rc);
		(void)teardown(s);
#ifdef PS5WL_PS5
		s->startup_in_progress = false;
#endif
		return rc;
	}
	s->booted = true;
	s->state = PS5WL_SESSION_RUNNING;
	wlr_log(WLR_INFO, "session: guest booted (%s)", s->ops.name != NULL ? s->ops.name : "ops");
#ifdef PS5WL_PS5
	s->startup_in_progress = false;
#endif
	return 0;
}

void ps5wl_session_quit(struct ps5wl_session *s, bool force) {
	int rc;

	switch (s->state) {
	case PS5WL_SESSION_DONE:
		return;
	case PS5WL_SESSION_IDLE:
		if (s->start_quit == NULL) {        /* nothing is attached: done at the next loop turn, so the caller never re-enters */
			s->start_quit = wl_event_loop_add_idle(s->loop, on_idle_quit, s);
			if (s->start_quit == NULL) {
				finish(s);
			}
		}
		return;
	case PS5WL_SESSION_POWERING_OFF:
		if (force) {
			wlr_log(WLR_INFO, "session: forced quit");
			finish(s);
		}
		return;
	case PS5WL_SESSION_RUNNING:
		break;
	}

	if (s->ops.power_button == NULL) {
		wlr_log(WLR_INFO, "session: no power button on this guest; halting");
		finish(s);
		return;
	}
	rc = s->ops.power_button(s->ops.ctx);
	if (rc < 0) {
		wlr_log(WLR_ERROR, "session: power button failed: %d; halting", rc);
		finish(s);
		return;
	}
	s->state = PS5WL_SESSION_POWERING_OFF;
	s->poll = wl_event_loop_add_timer(s->loop, on_poll, s);
	s->deadline = wl_event_loop_add_timer(s->loop, on_deadline, s);
	if (s->poll == NULL || s->deadline == NULL ||
			wl_event_source_timer_update(s->poll, s->config.poll_ms) < 0 ||
			wl_event_source_timer_update(s->deadline, s->config.power_off_timeout_ms) < 0) {
		wlr_log(WLR_ERROR, "session: timers unavailable; halting");
		finish(s);
		return;
	}
	wlr_log(WLR_INFO, "session: power button sent; waiting up to %u ms for the guest", s->config.power_off_timeout_ms);
}

enum ps5wl_session_state ps5wl_session_state(const struct ps5wl_session *s) {
	return s->state;
}
