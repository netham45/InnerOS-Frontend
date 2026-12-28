/*
 * The Linux guest session owned by this process (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 6.2).
 *
 * ps5wl starts the compositor, gpud and PulseAudio, then attaches to the core, optionally donates guest RAM, boots the
 * guest and presents it.  The guest's lifetime is this process's lifetime, so leaving the compositor means ending the guest:
 *
 *   Quit:   power button -> wait (bounded) for the guest to stop -> HALT what is left -> RAM_RETURN -> DETACH -> done
 *
 * The ops table is the only thing that knows about the core (on the PS5: the loader's ml_attach/ml_dispatch and the control
 * ops of core/include/lkl_core_abi.h; see session_ps5.c).  The state machine here is plain C over a wl_event_loop, so a
 * host test can drive it with a fake guest (tests/session.c).
 *
 * Threading: the session lives on the loop of the session thread (session_thread.h), never on the wlroots thread. On the PS5
 * only session_start_async.c owns attach/donate/boot on a worker; nothing touches session state until that worker completes.
 * Quit/teardown then run on the session thread; HALT/DETACH block only that thread. Host and command-backed sessions start
 * synchronously before the session thread runs. ps5wl_session_state may be read from any thread.
 */
#ifndef PS5WL_SESSION_H
#define PS5WL_SESSION_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

struct wl_event_loop;

/* What guest_state() reports. */
enum ps5wl_guest_state {
	PS5WL_GUEST_RUNNING = 1,    /* booting or running: it can still be asked to power off */
	PS5WL_GUEST_STOPPED = 0,    /* halted or powered off: nothing more to wait for */
	PS5WL_GUEST_FAILED = 2,     /* the core died; HALT is still required */
};

/*
 * Every op returns 0 on success and a negative errno on failure, except guest_state().
 * donate_ram/ram_return and power_button are optional. Without a power button,
 * Shut down leaves the guest running; Force off explicitly HALTs it.
 */
struct ps5wl_session_ops {
	void *ctx;
	const char *name;
	int (*attach)(void *ctx);           /* take control of the core as its controller (keep mode, BIND = lifetime-bound) */
	int (*donate_ram)(void *ctx);       /* optional: donate the foreground app's direct memory (gated by the safety rules) */
	int (*boot)(void *ctx);             /* INIT/BOOT the guest */
	int (*power_button)(void *ctx);     /* optional: KEY_POWER press+release into the guest's virtio-input keyboard */
	int (*guest_state)(void *ctx);      /* enum ps5wl_guest_state, or a negative errno when the core cannot be read */
	int (*halt)(void *ctx, unsigned timeout_ms);    /* bounded HALT; fine to call on an already stopped guest */
	int (*ram_return)(void *ctx);       /* optional: give a donation back (after HALT) */
	int (*detach)(void *ctx);           /* hand the control vector back; the last op of every session */
};

struct ps5wl_session_result {
	bool clean;
	int halt_errno; /* positive errno from the final HALT, or zero */
	const char *reason; /* fixed identifier */
};

struct ps5wl_session_config {
	unsigned poll_ms;                   /* guest_state() poll period (default 250) */
	unsigned halt_timeout_ms;           /* bound handed to the HALT op (default 3000) */
	struct ps5wl_session_result *result; /* optional, filled after teardown */
	atomic_int *state_mirror;           /* optional: every state change is stored here too, for threads that must outlive the session */
	void (*state_changed)(void *data, int state); /* optional: called on the session's thread after every state change (enum ps5wl_session_state) */
	void (*halt_stuck)(void *data);     /* optional, PS5: HALT was refused for 20 s. Ends the process (does not return on the console); its process_exit handler finishes the HALT */
	void *state_data;
};

enum ps5wl_session_state {
	PS5WL_SESSION_IDLE,         /* created, not started (or start failed and rolled back) */
	PS5WL_SESSION_RUNNING,
	PS5WL_SESSION_POWERING_OFF, /* power button sent; waiting for the guest to stop */
	PS5WL_SESSION_STOPPING,     /* teardown started; native HALT may still retry */
	PS5WL_SESSION_DONE,         /* torn down; the done callback has run */
};

/* The guest kernel is up and its desktop can still take input: the power button only asks it to stop (a desktop shows its own
 * "Shut down?" dialog, or ignores the button), so the pointer, keyboard and pad stay the guest's until it has really stopped. */
static inline bool ps5wl_session_guest_alive(enum ps5wl_session_state state) {
	return state == PS5WL_SESSION_RUNNING || state == PS5WL_SESSION_POWERING_OFF;
}

struct ps5wl_session;

/* done(data, clean) runs exactly once, after the last teardown op; clean is false if any teardown op failed. */
typedef void (*ps5wl_session_done_fn)(void *data, bool clean);

struct ps5wl_session *ps5wl_session_create(struct wl_event_loop *loop, const struct ps5wl_session_ops *ops,
		const struct ps5wl_session_config *config, ps5wl_session_done_fn done, void *data);
void ps5wl_session_destroy(struct ps5wl_session *session);

/* attach -> donate -> boot.  On failure the steps already taken are undone (HALT, ram_return, detach), the state stays IDLE
 * and the first failing step's negative errno is returned. */
int ps5wl_session_start(struct ps5wl_session *session);

/* Arm RUNNING-state poweroff detection on the event-loop thread, after start
 * returns (on PS5, after joining the startup worker). */
void ps5wl_session_watch(struct ps5wl_session *session);

/*
 * Ask the session to end. From RUNNING: send the power button, then wait
 * indefinitely for guest poweroff (or an explicit force=true request to HALT).
 * Asked again while it waits, it sends the power button again: the guest may
 * have been told to go on at its own shutdown dialog.
 * From IDLE, completion is deferred to the next loop turn. Calls after
 * teardown has started are ignored.
 */
void ps5wl_session_quit(struct ps5wl_session *session, bool force);

enum ps5wl_session_state ps5wl_session_state(const struct ps5wl_session *session);

#endif
