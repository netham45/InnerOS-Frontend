/*
 * The session thread: everything about the guest's life and the process's exit that must keep working while the wlroots thread
 * is stuck in a GPU call.
 *
 * It owns the session (attach, boot, the guest-state poll, the power button, HALT and its retries, RAM return, detach), the quit
 * state machine (Quit prompt, chords, SIGINT/SIGTERM/SIGUSR1), the bounded exit when the GPU queue is lost, the startup worker's
 * completion, the guest-diagnostics timers, and the teardown of the services that outlive the wlroots objects (audio, gpud).
 * It runs a wl_event_loop of its own: nothing here is ever registered on the wl_display's loop.
 *
 * The wlroots thread (W) and this thread (S) talk through two eventfds and two atomic words, nothing else:
 *   W -> S  requests  (ps5wl_st_quit, ps5wl_st_gpu_dead, ps5wl_st_shutdown, ps5wl_st_stop_services): a bit in `req` plus the
 *           request eventfd.  Never blocks, safe from any thread (the input thread's chords use ps5wl_st_quit too).
 *   S -> W  events    (PS5WL_ST_EV_*): a bit in `ev` plus the event eventfd, which W registers on the wl_display's loop.
 * ps5wl_st_shutdown / ps5wl_st_stop_services block W, but only after its loop has ended (nothing left to serve).
 *
 * When W does not answer PS5WL_ST_EV_TERMINATE within ops.wlroots_ack_ms the session thread stops the services itself and ends
 * the process (ops.exit_process, which does not return on the console): a wedged GPU call on W no longer decides whether the console can be left.
 */
#ifndef PS5WL_SESSION_THREAD_H
#define PS5WL_SESSION_THREAD_H

#include <stdbool.h>
#include <stdint.h>

#include "session.h"

struct wl_event_loop;
struct ps5wl_st;

enum {
	PS5WL_ST_EV_TERMINATE = 1u << 0,    /* the session ended (or never started): leave the wlroots loop */
	PS5WL_ST_EV_STARTED = 1u << 1,      /* the guest booted: the wlroots side may route input to it */
	PS5WL_ST_EV_STATE = 1u << 2,        /* the session state changed: recompute who owns the native input */
};

struct ps5wl_st_ops {
	void *data;
	/* All hooks run on the session thread, except where noted; every one is optional. */
	void (*thread_init)(void *data, struct ps5wl_st *st, struct wl_event_loop *loop);   /* once, before the loop is served */
	void (*session_closing)(void *data);                    /* before the session is destroyed (final guest log drain) */
	void (*session_closed)(void *data);                     /* after it was destroyed (result file, diagnostics cleanup) */
	void (*start_job_join)(void *data, void *job);          /* a startup worker was still in flight when the session had to end */
	void (*stop_services)(void *data);                      /* audio and gpud; the caller holds a lock, one call at a time */
	void (*signal_received)(void *data, int signo);
	bool (*gpu_queue_lost)(void *data);
	void (*gpu_last_resort)(void *data);                    /* the guest did not stop after Force off on a lost GPU */
	void (*exit_process)(void *data, int status); /* W did not answer a terminate request, or the core refused HALT for too long */
	unsigned wlroots_ack_ms;                                /* 0: never force the exit */
	unsigned gpu_shutdown_ms, gpu_force_ms;                 /* the stages of the bounded exit after a GPU loss */
	bool quit_hangs;                                        /* host tests: a quit that never completes */
};

/* The session ops may be NULL (a plain compositor: Quit just ends it).  The session is created on this thread's loop but not started. */
struct ps5wl_st *ps5wl_st_create(const struct ps5wl_st_ops *ops, const struct ps5wl_session_ops *session_ops,
		const struct ps5wl_session_config *session_config);
bool ps5wl_st_has_session(const struct ps5wl_st *st);
/* Before ps5wl_st_run: the host/command session starts synchronously. After a failure the session is gone (plain compositor). */
int ps5wl_st_start_session_sync(struct ps5wl_st *st);
int ps5wl_st_run(struct ps5wl_st *st);                      /* spawns the thread; thread_init runs on it */
void ps5wl_st_destroy(struct ps5wl_st *st);                 /* joins the thread (after ps5wl_st_shutdown) */

/* Callable from any thread, never blocks. */
void ps5wl_st_quit(struct ps5wl_st *st, bool force);
void ps5wl_st_gpu_dead(struct ps5wl_st *st);                /* the GPU cannot be used again: start the bounded exit */
bool ps5wl_st_gpu_is_dead(const struct ps5wl_st *st);
enum ps5wl_session_state ps5wl_st_state(const struct ps5wl_st *st);

/* The wlroots side. */
int ps5wl_st_event_fd(const struct ps5wl_st *st);           /* register on the wl_display's loop, readable */
unsigned ps5wl_st_take_events(struct ps5wl_st *st);         /* drain the fd, return PS5WL_ST_EV_* bits */
void ps5wl_st_main_acked(struct ps5wl_st *st);              /* W saw the terminate request (or left its loop by itself) */
void ps5wl_st_shutdown(struct ps5wl_st *st);                /* after W's loop: blocks until the session is closed (HALT retained until it succeeds) */
void ps5wl_st_stop_services(struct ps5wl_st *st);           /* blocks until audio and gpud are stopped */

/* Session-thread hooks only. */
void ps5wl_st_post_event(struct ps5wl_st *st, unsigned events);
void ps5wl_st_quit_local(struct ps5wl_st *st, bool force);
struct ps5wl_session *ps5wl_st_session(struct ps5wl_st *st);
void ps5wl_st_set_start_job(struct ps5wl_st *st, void *job);   /* a startup worker is in flight: quits wait for it */
void *ps5wl_st_take_start_job(struct ps5wl_st *st);
void ps5wl_st_end(struct ps5wl_st *st);                     /* the session cannot go on (start failed): close it and leave the compositor */
bool ps5wl_st_start_finished(struct ps5wl_st *st);          /* applies a quit that arrived during the start; true if there was one */

#endif
