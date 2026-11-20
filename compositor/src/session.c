#include "session.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-core.h>
#include <wlr/util/log.h>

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
	struct wl_event_source *poll;       /* guest_state() poll while powering off */
	struct wl_event_source *deadline;   /* end of the wait for the guest's own poweroff */
	struct wl_event_source *start_quit; /* deferred teardown for a quit requested outside an event callback */
};

static const struct ps5wl_session_config defaults = {
	.poll_ms = 250,
	.power_off_timeout_ms = 60000,
	.halt_timeout_ms = 3000,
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
}

/* Undo what was taken, in reverse order.  Every op is tried even if an earlier one failed; returns true if all succeeded. */
static bool teardown(struct ps5wl_session *s) {
	bool clean = true;
	int rc;

	stop_timers(s);
	if (s->attached) {
		rc = s->ops.halt(s->ops.ctx, s->config.halt_timeout_ms);
		if (rc < 0) {
			wlr_log(WLR_ERROR, "session: HALT failed: %d", rc);
			clean = false;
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
	return clean;
}

static void finish(struct ps5wl_session *s) {
	bool clean = teardown(s);

	s->state = PS5WL_SESSION_DONE;
	wlr_log(WLR_INFO, "session: done, %s", clean ? "clean" : "with teardown errors");
	if (s->done != NULL) {
		s->done(s->data, clean);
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
		(void)teardown(s);      /* never leave a guest running behind a destroyed session */
	}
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
	s->state = PS5WL_SESSION_RUNNING;
	wlr_log(WLR_INFO, "session: guest booted (%s)", s->ops.name != NULL ? s->ops.name : "ops");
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
