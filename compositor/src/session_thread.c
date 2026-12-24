/* The session thread (session_thread.h). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "session_thread.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/util/log.h>
#include "thread_hb.h"

enum {
	REQ_QUIT = 1u << 0,
	REQ_FORCE = 1u << 1,
	REQ_SHUTDOWN = 1u << 2,
	REQ_STOP_SERVICES = 1u << 3,
	REQ_GPU_DEAD = 1u << 4,
	REQ_EXIT = 1u << 5,
};

#define GPU_WATCH_MS 1000

struct ps5wl_st {
	struct ps5wl_st_ops ops;
	struct wl_event_loop *loop;
	struct ps5wl_session *session;      /* session thread only once the thread runs */
	bool has_session;
	atomic_int state_mirror;

	pthread_t thread;
	bool thread_running;
	int req_fd, ev_fd;
	atomic_uint req, ev;
	atomic_bool main_acked, gpu_dead;

	struct wl_event_source *req_source, *signals[3], *exit_timer, *gpu_timer, *finalize_idle, *hb_timer;
	struct ps5_hb *hb;                  /* heartbeat slot (thread_hb.h), registered by the session thread */

	/* session thread only */
	void *start_job;
	bool quit_pending, quit_force;
	bool finalized, terminate_posted, shutting_down, exiting;
	int done_clean;                     /* -1: the session's done callback has not run */
	unsigned gpu_stage;
	uint64_t gpu_since_ms;

	pthread_mutex_t mu;                 /* the two waits of the wlroots thread, and one stop_services at a time */
	pthread_cond_t cv;
	bool shutdown_done, services_done;
};

static uint64_t now_ms(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static void wake(int fd) {
	const uint64_t one = 1;
	ssize_t rc;
	do {
		rc = write(fd, &one, sizeof(one));
	} while (rc < 0 && errno == EINTR);   /* EAGAIN: the counter is saturated, the reader is already woken */
}

static void drain(int fd) {
	uint64_t value;
	ssize_t rc;
	do {
		rc = read(fd, &value, sizeof(value));
	} while (rc < 0 && errno == EINTR);
}

/* ---- session thread: the end of the session ------------------------------------------------------------------------------------- */

static void run_services(struct ps5wl_st *st) {
	pthread_mutex_lock(&st->mu);
	if (!st->services_done) {
		if (st->ops.stop_services != NULL) {
			ps5_hb_enter(st->hb, "stop_services");
			st->ops.stop_services(st->ops.data);
			ps5_hb_leave(st->hb);
		}
		st->services_done = true;
	}
	pthread_cond_broadcast(&st->cv);
	pthread_mutex_unlock(&st->mu);
}

/* The session thread has no per-turn loop of its own (it sleeps in epoll between events): a timer beats for it. A callback that blocks (HALT retries,
 * the startup join, gpud stop) stops the beats and the watchdog names the phase. */
static int hb_cb(void *data) {
	struct ps5wl_st *st = data;
	ps5_hb_beat(st->hb);
	wl_event_source_timer_update(st->hb_timer, 250);
	return 0;
}

static void finalize_phases(struct ps5wl_st *st) {
	if (st->finalized)
		return;
	st->finalized = true;
	if (st->start_job != NULL) {
		void *job = st->start_job;
		st->start_job = NULL;
		wlr_log(WLR_INFO, "session thread: waiting for the startup worker before the session can end");
		if (st->ops.start_job_join != NULL)
			st->ops.start_job_join(st->ops.data, job);
	}
	if (st->ops.session_closing != NULL)
		st->ops.session_closing(st->ops.data);
	if (st->session != NULL) {
		ps5wl_session_destroy(st->session);   /* a no-op after a normal Quit; never leaves a guest running behind us */
		st->session = NULL;
	}
	atomic_store_explicit(&st->state_mirror, (int)PS5WL_SESSION_DONE, memory_order_release);
	if (st->done_clean >= 0)
		wlr_log(WLR_INFO, "guest session ended (%s); leaving the compositor", st->done_clean ? "clean" : "with errors");
	if (st->ops.session_closed != NULL)
		st->ops.session_closed(st->ops.data);
}
static void finalize(struct ps5wl_st *st) {
	ps5_hb_enter(st->hb, "finalize");
	finalize_phases(st);
	ps5_hb_leave(st->hb);
}

static int exit_timer_fired(void *data) {
	struct ps5wl_st *st = data;

	if (atomic_load_explicit(&st->main_acked, memory_order_acquire) || st->shutting_down)
		return 0;
	wlr_log(WLR_ERROR, "session thread: the wlroots thread did not answer the terminate request in %u ms; stopping audio and gpud and ending the process without its teardown",
		st->ops.wlroots_ack_ms);
	run_services(st);
	if (st->ops.exit_process != NULL)
		st->ops.exit_process(st->ops.data, 1);
	return 0;
}

static void post_terminate(struct ps5wl_st *st) {
	if (st->terminate_posted)
		return;
	st->terminate_posted = true;
	ps5wl_st_post_event(st, PS5WL_ST_EV_TERMINATE);
	if (st->ops.wlroots_ack_ms != 0 && !st->shutting_down) {
		if (st->exit_timer == NULL)
			st->exit_timer = wl_event_loop_add_timer(st->loop, exit_timer_fired, st);
		if (st->exit_timer != NULL)
			wl_event_source_timer_update(st->exit_timer, (int)st->ops.wlroots_ack_ms);
	}
}

static void finalize_idle_cb(void *data) {
	struct ps5wl_st *st = data;

	st->finalize_idle = NULL;
	finalize(st);
	post_terminate(st);
}

/* The session's done callback runs inside the session's own timer callback: it may not free the session, so closing it waits for the next turn. */
void ps5wl_st_end(struct ps5wl_st *st) {
	if (st->finalize_idle == NULL)
		st->finalize_idle = wl_event_loop_add_idle(st->loop, finalize_idle_cb, st);
	if (st->finalize_idle == NULL)
		finalize_idle_cb(st);
}

static void session_done_cb(void *data, bool clean) {
	struct ps5wl_st *st = data;

	st->done_clean = clean ? 1 : 0;
	ps5wl_st_end(st);
}

/* ---- session thread: the bounded exit after a GPU loss ------------------------------------------------------------------------- */

static void gpu_begin(struct ps5wl_st *st) {
	bool expected = false;

	if (!atomic_compare_exchange_strong(&st->gpu_dead, &expected, true) && st->gpu_since_ms != 0)
		return;
	if (st->gpu_since_ms == 0)
		st->gpu_since_ms = now_ms();
	if (st->gpu_timer != NULL)
		wl_event_source_timer_update(st->gpu_timer, GPU_WATCH_MS);
}

static int gpu_tick(void *data) {
	struct ps5wl_st *st = data;

	if (!atomic_load(&st->gpu_dead)) {
		/* a quit is in progress and the queue is fine so far: it may be lost while the guest HALTs */
		if (st->ops.gpu_queue_lost != NULL && st->ops.gpu_queue_lost(st->ops.data)) {
			wlr_log(WLR_ERROR, "GPU lost for good (the GPU queue was lost while the guest was being stopped: its HALT cannot complete): shutting the guest down; no more rendering");
			gpu_begin(st);
		} else {
			wl_event_source_timer_update(st->gpu_timer, GPU_WATCH_MS);
		}
		return 0;
	}
	if (st->gpu_since_ms == 0)
		st->gpu_since_ms = now_ms();
	const uint64_t elapsed = now_ms() - st->gpu_since_ms;
	if (st->gpu_stage == 0 && elapsed >= st->ops.gpu_shutdown_ms) {
		st->gpu_stage = 1;
		wlr_log(WLR_ERROR, "GPU lost: the guest did not shut down in %u ms; Force off", st->ops.gpu_shutdown_ms);
		ps5wl_st_quit_local(st, true);
	} else if (st->gpu_stage == 1 && elapsed >= (uint64_t)st->ops.gpu_shutdown_ms + st->ops.gpu_force_ms) {
		st->gpu_stage = 2;
		wlr_log(WLR_ERROR, "GPU lost: the guest did not stop after Force off; ending the process");
		if (st->ops.gpu_last_resort != NULL)
			st->ops.gpu_last_resort(st->ops.data);
		else
			post_terminate(st);
	}
	wl_event_source_timer_update(st->gpu_timer, GPU_WATCH_MS);
	return 0;
}

/* A quit starts the watch: with the queue lost the bounded exit begins now, otherwise the queue is watched while the quit is in progress. */
static void gpu_watch(struct ps5wl_st *st) {
	if (atomic_load(&st->gpu_dead) || st->gpu_timer == NULL)
		return;
	if (st->ops.gpu_queue_lost != NULL && st->ops.gpu_queue_lost(st->ops.data)) {
		wlr_log(WLR_ERROR, "GPU lost for good (quit requested while the GPU queue is lost: the guest's HALT cannot complete): shutting the guest down; no more rendering");
		gpu_begin(st);
	} else {
		wl_event_source_timer_update(st->gpu_timer, GPU_WATCH_MS);
	}
}

/* ---- session thread: quit ------------------------------------------------------------------------------------------------------- */

void ps5wl_st_quit_local(struct ps5wl_st *st, bool force) {
	gpu_watch(st);
	if (st->ops.quit_hangs) {
		wlr_log(WLR_INFO, "quit requested (force=%d): test: it does not complete", (int)force);
		return;
	}
	if (st->start_job != NULL) {
		wlr_log(WLR_INFO, "quit deferred: BOOT worker still in flight force=%u", (unsigned)force);
		st->quit_pending = true;
		st->quit_force |= force;
		return;     /* the worker alone owns session state until startup completes */
	}
	if (st->session != NULL) {
		wlr_log(WLR_INFO, "guest shutdown request begin force=%u", (unsigned)force);
		ps5wl_session_quit(st->session, force);
		wlr_log(WLR_INFO, "guest shutdown request returned");
	} else {
		wlr_log(WLR_INFO, "quit: no session; leaving the compositor");
		post_terminate(st);
	}
}

bool ps5wl_st_start_finished(struct ps5wl_st *st) {
	if (!st->quit_pending)
		return false;
	const bool force = st->quit_force;
	st->quit_pending = false;
	st->quit_force = false;
	ps5wl_st_quit_local(st, force);
	return true;
}

void ps5wl_st_set_start_job(struct ps5wl_st *st, void *job) {
	st->start_job = job;
}

void *ps5wl_st_take_start_job(struct ps5wl_st *st) {
	void *job = st->start_job;

	st->start_job = NULL;
	return job;
}

struct ps5wl_session *ps5wl_st_session(struct ps5wl_st *st) {
	return st->session;
}

static int signal_cb(int signo, void *data) {
	struct ps5wl_st *st = data;

	/* SIGINT/SIGTERM ask the guest to shut down without forcing it on repetition. SIGUSR1 is an explicit force-off request. */
	if (st->ops.signal_received != NULL)
		st->ops.signal_received(st->ops.data, signo);
	ps5wl_st_quit_local(st, signo == SIGUSR1);
	return 0;
}

static int request_cb(int fd, uint32_t mask, void *data) {
	struct ps5wl_st *st = data;

	(void)mask;
	drain(fd);
	const unsigned req = atomic_exchange_explicit(&st->req, 0, memory_order_acq_rel);
	if (req & REQ_EXIT)
		st->exiting = true;
	if (req & REQ_GPU_DEAD)
		gpu_begin(st);
	if (req & REQ_QUIT)
		ps5wl_st_quit_local(st, (req & REQ_FORCE) != 0);
	if (req & REQ_STOP_SERVICES)
		run_services(st);
	if (req & REQ_SHUTDOWN) {
		st->shutting_down = true;
		if (st->exit_timer != NULL)
			wl_event_source_timer_update(st->exit_timer, 0);
		finalize(st);
		pthread_mutex_lock(&st->mu);
		st->shutdown_done = true;
		pthread_cond_broadcast(&st->cv);
		pthread_mutex_unlock(&st->mu);
	}
	return 0;
}

static void *thread_main(void *arg) {
	struct ps5wl_st *st = arg;

	st->hb = ps5_hb_register("session", 1500);
	if (st->hb_timer != NULL)
		wl_event_source_timer_update(st->hb_timer, 250);
	ps5_hb_enter(st->hb, "thread_init");
	if (st->ops.thread_init != NULL)
		st->ops.thread_init(st->ops.data, st, st->loop);
	ps5_hb_leave(st->hb);
	for (;;) {
		if (st->exiting)
			break;
		if (wl_event_loop_dispatch(st->loop, -1) < 0 && errno != EINTR) {
			wlr_log(WLR_ERROR, "session thread: dispatch failed errno=%d", errno);
			const struct timespec pause = { .tv_nsec = 10000000 };
			nanosleep(&pause, NULL);
		}
	}
	ps5_hb_idle(st->hb);                /* the thread is ending: nothing left to watch */
	return NULL;
}

/* ---- creation and the any-thread API -------------------------------------------------------------------------------------------- */

/* The session's state changed (on this thread): the wlroots side recomputes who owns the native input (no polling timer). */
static void state_changed_cb(void *data, int state) {
	(void)state;
	ps5wl_st_post_event(data, PS5WL_ST_EV_STATE);
}

/* The core refused HALT for too long (on this thread): leave through the process's exit. */
static void halt_stuck_cb(void *data) {
	struct ps5wl_st *st = data;

	if (st->ops.exit_process != NULL)
		st->ops.exit_process(st->ops.data, 1);
}

struct ps5wl_st *ps5wl_st_create(const struct ps5wl_st_ops *ops, const struct ps5wl_session_ops *session_ops,
		const struct ps5wl_session_config *session_config) {
	struct ps5wl_st *st = calloc(1, sizeof(*st));

	if (st == NULL)
		return NULL;
	st->ops = *ops;
	st->req_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	st->ev_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	st->loop = wl_event_loop_create();
	pthread_mutex_init(&st->mu, NULL);
	pthread_cond_init(&st->cv, NULL);
	atomic_init(&st->state_mirror, (int)PS5WL_SESSION_IDLE);
	st->done_clean = -1;
	if (st->req_fd < 0 || st->ev_fd < 0 || st->loop == NULL)
		goto fail;
	st->req_source = wl_event_loop_add_fd(st->loop, st->req_fd, WL_EVENT_READABLE, request_cb, st);
	st->gpu_timer = wl_event_loop_add_timer(st->loop, gpu_tick, st);
	st->hb_timer = wl_event_loop_add_timer(st->loop, hb_cb, st);
	static const int signals[3] = { SIGINT, SIGTERM, SIGUSR1 };
	for (unsigned i = 0; i < 3; i++) {
		st->signals[i] = wl_event_loop_add_signal(st->loop, signals[i], signal_cb, st);
		if (st->signals[i] == NULL)
			goto fail;
	}
	if (st->req_source == NULL || st->gpu_timer == NULL)
		goto fail;
	if (session_ops != NULL) {
		struct ps5wl_session_config config = session_config != NULL ? *session_config : (struct ps5wl_session_config){0};
		config.state_mirror = &st->state_mirror;
		config.state_changed = state_changed_cb;
		config.halt_stuck = halt_stuck_cb;
		config.state_data = st;
		st->session = ps5wl_session_create(st->loop, session_ops, &config, session_done_cb, st);
		if (st->session == NULL)
			goto fail;
		st->has_session = true;
	}
	return st;
fail:
	st->thread_running = false;
	ps5wl_st_destroy(st);
	return NULL;
}

bool ps5wl_st_has_session(const struct ps5wl_st *st) {
	return st->has_session;
}

int ps5wl_st_start_session_sync(struct ps5wl_st *st) {
	if (st->session == NULL)
		return -ENODEV;
	int rc = ps5wl_session_start(st->session);
	if (rc < 0) {
		ps5wl_session_destroy(st->session);
		st->session = NULL;
		st->has_session = false;
		return rc;
	}
	ps5wl_session_watch(st->session);
	return 0;
}

int ps5wl_st_run(struct ps5wl_st *st) {
	int rc = pthread_create(&st->thread, NULL, thread_main, st);

	if (rc != 0)
		return -rc;
	st->thread_running = true;
	return 0;
}

void ps5wl_st_destroy(struct ps5wl_st *st) {
	if (st == NULL)
		return;
	if (st->thread_running) {
		atomic_fetch_or(&st->req, REQ_EXIT);
		wake(st->req_fd);
		pthread_join(st->thread, NULL);
	}
	if (st->session != NULL)
		ps5wl_session_destroy(st->session);
	if (st->loop != NULL)
		wl_event_loop_destroy(st->loop);
	if (st->req_fd >= 0)
		close(st->req_fd);
	if (st->ev_fd >= 0)
		close(st->ev_fd);
	pthread_mutex_destroy(&st->mu);
	pthread_cond_destroy(&st->cv);
	free(st);
}

static void request(struct ps5wl_st *st, unsigned bits) {
	atomic_fetch_or_explicit(&st->req, bits, memory_order_acq_rel);
	wake(st->req_fd);
}

void ps5wl_st_quit(struct ps5wl_st *st, bool force) {
	request(st, REQ_QUIT | (force ? REQ_FORCE : 0));
}

void ps5wl_st_gpu_dead(struct ps5wl_st *st) {
	atomic_store_explicit(&st->gpu_dead, true, memory_order_release);   /* the wlroots side stops rendering at once; the clock starts on the session thread */
	request(st, REQ_GPU_DEAD);
}

bool ps5wl_st_gpu_is_dead(const struct ps5wl_st *st) {
	return atomic_load_explicit(&st->gpu_dead, memory_order_acquire);
}

enum ps5wl_session_state ps5wl_st_state(const struct ps5wl_st *st) {
	return (enum ps5wl_session_state)atomic_load_explicit(&((struct ps5wl_st *)st)->state_mirror, memory_order_acquire);
}

int ps5wl_st_event_fd(const struct ps5wl_st *st) {
	return st->ev_fd;
}

void ps5wl_st_post_event(struct ps5wl_st *st, unsigned events) {
	atomic_fetch_or_explicit(&st->ev, events, memory_order_acq_rel);
	wake(st->ev_fd);
}

unsigned ps5wl_st_take_events(struct ps5wl_st *st) {
	drain(st->ev_fd);
	return atomic_exchange_explicit(&st->ev, 0, memory_order_acq_rel);
}

void ps5wl_st_main_acked(struct ps5wl_st *st) {
	atomic_store_explicit(&st->main_acked, true, memory_order_release);
}

void ps5wl_st_shutdown(struct ps5wl_st *st) {
	ps5wl_st_main_acked(st);
	if (!st->thread_running) {      /* the thread never started: nobody else touches the session */
		st->shutting_down = true;
		finalize(st);
		return;
	}
	request(st, REQ_SHUTDOWN);
	pthread_mutex_lock(&st->mu);
	while (!st->shutdown_done)
		pthread_cond_wait(&st->cv, &st->mu);
	pthread_mutex_unlock(&st->mu);
}

void ps5wl_st_stop_services(struct ps5wl_st *st) {
	if (!st->thread_running) {
		run_services(st);
		return;
	}
	request(st, REQ_STOP_SERVICES);
	pthread_mutex_lock(&st->mu);
	while (!st->services_done)
		pthread_cond_wait(&st->cv, &st->mu);
	pthread_mutex_unlock(&st->mu);
}
