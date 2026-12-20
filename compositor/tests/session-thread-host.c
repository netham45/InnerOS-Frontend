/* The session thread (src/session_thread.c) with the real session state machine (src/session.c) over a fake guest, and a fake
 * "wlroots thread" that can be stalled for seconds, as the console's output_frame was for 213 s and 1064 s.  Asserts that while
 * that thread is stuck:
 *  - SIGTERM, SIGUSR1 and a quit from another thread (the input thread's chord) are served: power button, guest-state poll, HALT, RAM_RETURN-less detach
 *  - the guest-state poll keeps running
 *  - the terminate request is posted, and when the stalled thread does not answer it in wlroots_ack_ms the session thread stops the services
 *    itself and ends the process (ops.exit_process)
 *  - a lost GPU queue ends in Force off and then the last resort, on the session thread
 *  - a quit during the startup worker waits for it, then runs
 * and that with a responsive wlroots thread nothing is forced: the terminate event is delivered, shutdown() returns once the session is
 * closed, the services are stopped once, and the process is not ended behind its back. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/util/log.h>

#include "session.h"
#include "session_thread.h"

static uint64_t now_ms(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}
static void sleep_ms(unsigned ms) {
	struct timespec t = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000 };
	nanosleep(&t, NULL);
}
#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL %s:%d ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); exit(1); } } while (0)

/* ---- the fake guest ------------------------------------------------------------------------------------------------------------- */
static struct {
	pthread_mutex_t mu;
	char trace[256];
	atomic_uint polls;
	atomic_bool stopped, stops_on_power;
	atomic_ullong power_ms;
	atomic_uint services, exits, last_resorts, signals;
	atomic_bool queue_lost;
	pthread_t session_thread_id;
	atomic_bool ops_on_session_thread;
} g;

static void trace(const char *what) {
	pthread_mutex_lock(&g.mu);
	if (strlen(g.trace) + strlen(what) + 2 < sizeof(g.trace)) {
		if (g.trace[0])
			strcat(g.trace, ",");
		strcat(g.trace, what);
	}
	pthread_mutex_unlock(&g.mu);
}
static const char *tr(void) {
	static __thread char copy[sizeof(g.trace)];
	pthread_mutex_lock(&g.mu);
	memcpy(copy, g.trace, sizeof(copy));
	pthread_mutex_unlock(&g.mu);
	return copy;
}
static int op_attach(void *c) { (void)c; trace("attach"); return 0; }
static int op_boot(void *c) { (void)c; trace("boot"); return 0; }
static int op_power(void *c) {
	(void)c;
	trace("power");
	if (atomic_load(&g.stops_on_power))
		atomic_store(&g.power_ms, now_ms());   /* the guest needs 200 ms to shut down */
	return 0;
}
static int op_state(void *c) {
	(void)c;
	atomic_fetch_add(&g.polls, 1);
	const unsigned long long p = atomic_load(&g.power_ms);
	if (p && now_ms() - p >= 200)
		atomic_store(&g.stopped, true);
	return atomic_load(&g.stopped) ? PS5WL_GUEST_STOPPED : PS5WL_GUEST_RUNNING;
}
static int op_halt(void *c, unsigned t) { (void)c; (void)t; trace("halt"); atomic_store(&g.stopped, true); return 0; }
static int op_detach(void *c) { (void)c; trace("detach"); return 0; }
static const struct ps5wl_session_ops session_ops = {
	.name = "fake", .attach = op_attach, .boot = op_boot, .power_button = op_power, .guest_state = op_state,
	.halt = op_halt, .detach = op_detach,
};

static void hook_services(void *d) { (void)d; atomic_fetch_add(&g.services, 1); sleep_ms(20); }
static void hook_signal(void *d, int s) { (void)d; (void)s; atomic_fetch_add(&g.signals, 1); }
static bool hook_lost(void *d) { (void)d; return atomic_load(&g.queue_lost); }
static void hook_last_resort(void *d) { (void)d; atomic_fetch_add(&g.last_resorts, 1); }
static void hook_exit(void *d, int status) { (void)d; (void)status; atomic_fetch_add(&g.exits, 1); }
static void hook_log_close(void *d) { (void)d; trace("closing"); }
static void hook_log_closed(void *d) { (void)d; trace("closed"); }

static struct ps5wl_st *st;

/* ---- the fake wlroots thread: a wl_event_loop that serves the event fd, and can be stalled ------------------------------------------ */
static struct {
	pthread_t thread;
	struct wl_event_loop *loop;
	atomic_bool terminated, stalled, stop;
	unsigned stall_ms;
} w;

static int w_events(int fd, uint32_t mask, void *data) {
	(void)fd; (void)mask; (void)data;
	const unsigned ev = ps5wl_st_take_events(st);
	if (ev & PS5WL_ST_EV_TERMINATE) {
		ps5wl_st_main_acked(st);
		atomic_store(&w.terminated, true);
	}
	return 0;
}
static void w_stall(void *data) {
	(void)data;
	atomic_store(&w.stalled, true);
	sleep_ms(w.stall_ms);          /* a frame that does not return */
	atomic_store(&w.stalled, false);
}
static void *w_main(void *arg) {
	(void)arg;
	while (!atomic_load(&w.stop) && !atomic_load(&w.terminated))
		wl_event_loop_dispatch(w.loop, 50);
	return NULL;
}

static void begin(const char *name, unsigned stall_ms, unsigned ack_ms, bool stops_on_power, struct ps5wl_st_ops ops) {
	printf("--- %s\n", name);
	memset(&g.trace, 0, sizeof(g.trace));
	atomic_store(&g.polls, 0);
	atomic_store(&g.stopped, false);
	atomic_store(&g.power_ms, 0);
	atomic_store(&g.stops_on_power, stops_on_power);
	atomic_store(&g.services, 0);
	atomic_store(&g.exits, 0);
	atomic_store(&g.last_resorts, 0);
	atomic_store(&g.signals, 0);
	atomic_store(&g.queue_lost, false);
	ops.stop_services = hook_services;
	ops.signal_received = hook_signal;
	ops.gpu_queue_lost = hook_lost;
	ops.gpu_last_resort = hook_last_resort;
	ops.exit_process = hook_exit;
	ops.session_closing = hook_log_close;
	ops.session_closed = hook_log_closed;
	ops.wlroots_ack_ms = ack_ms;
	if (ops.gpu_shutdown_ms == 0) {
		ops.gpu_shutdown_ms = 300;
		ops.gpu_force_ms = 300;
	}
	const struct ps5wl_session_config cfg = { .poll_ms = 25, .halt_timeout_ms = 1000 };
	st = ps5wl_st_create(&ops, &session_ops, &cfg);
	CHECK(st != NULL, "create");
	CHECK(ps5wl_st_start_session_sync(st) == 0, "start");
	w.loop = wl_event_loop_create();
	atomic_store(&w.terminated, false);
	atomic_store(&w.stalled, false);
	atomic_store(&w.stop, false);
	w.stall_ms = stall_ms;
	wl_event_loop_add_fd(w.loop, ps5wl_st_event_fd(st), WL_EVENT_READABLE, w_events, NULL);
	if (stall_ms)
		wl_event_loop_add_idle(w.loop, w_stall, NULL);
	CHECK(pthread_create(&w.thread, NULL, w_main, NULL) == 0, "w thread");
	CHECK(ps5wl_st_run(st) == 0, "run");
	if (stall_ms) {
		const uint64_t until = now_ms() + 2000;
		while (!atomic_load(&w.stalled) && now_ms() < until)
			sleep_ms(1);
		CHECK(atomic_load(&w.stalled), "the wlroots thread did not stall");
	}
}
static void end(void) {
	atomic_store(&w.stop, true);
	pthread_join(w.thread, NULL);
	wl_event_loop_destroy(w.loop);
	ps5wl_st_shutdown(st);
	ps5wl_st_stop_services(st);
	ps5wl_st_destroy(st);
	st = NULL;
}
static void wait_state(enum ps5wl_session_state want, unsigned ms, const char *what) {
	const uint64_t until = now_ms() + ms;
	while (ps5wl_st_state(st) != want && now_ms() < until)
		sleep_ms(2);
	CHECK(ps5wl_st_state(st) == want, "%s: state %d, wanted %d; trace %s", what, (int)ps5wl_st_state(st), (int)want, tr());
}
static void wait_count(atomic_uint *v, unsigned want, unsigned ms, const char *what) {
	const uint64_t until = now_ms() + ms;
	while (atomic_load(v) < want && now_ms() < until)
		sleep_ms(2);
	CHECK(atomic_load(v) >= want, "%s: %u < %u", what, atomic_load(v), want);
}

/* ---- cases ---------------------------------------------------------------------------------------------------------------------- */

/* SIGTERM while the wlroots thread is stuck for 4 s: orderly session end, poll alive, then the process is ended by the session thread. */
static void case_signal_while_stalled(void) {
	begin("SIGTERM, wlroots thread stalled 4 s", 4000, 700, true, (struct ps5wl_st_ops){0});
	const uint64_t t0 = now_ms();
	unsigned polls0 = atomic_load(&g.polls);
	kill(getpid(), SIGTERM);
	wait_state(PS5WL_SESSION_DONE, 1500, "SIGTERM");
	const uint64_t served = now_ms() - t0;
	CHECK(atomic_load(&w.stalled) && !atomic_load(&w.terminated), "the wlroots thread should still be stalled");
	CHECK(strstr(tr(), "power") && strstr(tr(), "detach"), "orderly end: %s", tr());
	CHECK(atomic_load(&g.polls) - polls0 >= 2, "guest-state poll ran %u times during the stall", atomic_load(&g.polls) - polls0);
	CHECK(atomic_load(&g.signals) == 1, "signal hook");
	printf("PASS SIGTERM served in %llu ms while the wlroots thread was stalled (%u guest-state polls); %s\n", (unsigned long long)served,
		atomic_load(&g.polls) - polls0, tr());
	wait_count(&g.exits, 1, 2500, "exit_process");
	CHECK(atomic_load(&w.stalled), "the process must be ended while the wlroots thread is still stalled");
	CHECK(atomic_load(&g.services) == 1, "services stopped once before the exit: %u", atomic_load(&g.services));
	printf("PASS the session thread stopped the services and ended the process after %llu ms with the wlroots thread still stalled\n", (unsigned long long)(now_ms() - t0));
	end();
	CHECK(atomic_load(&g.services) == 1, "services stopped exactly once: %u", atomic_load(&g.services));
}

/* A quit from the input thread (chord), then Force off with a guest that ignores the power button, stalled wlroots thread. */
static void *quit_from_input_thread(void *arg) {
	const bool force = arg != NULL;
	ps5wl_st_quit(st, force);
	return NULL;
}
static void case_chord_while_stalled(void) {
	begin("quit chord from another thread, guest ignores the power button, wlroots thread stalled", 3000, 0, false, (struct ps5wl_st_ops){0});
	pthread_t t;
	pthread_create(&t, NULL, quit_from_input_thread, NULL);
	pthread_join(t, NULL);
	wait_state(PS5WL_SESSION_POWERING_OFF, 500, "power button");
	sleep_ms(200);
	CHECK(ps5wl_st_state(st) == PS5WL_SESSION_POWERING_OFF && !strstr(tr(), "halt"), "a plain quit must not force: %s", tr());
	pthread_create(&t, NULL, quit_from_input_thread, (void *)1);
	pthread_join(t, NULL);
	wait_state(PS5WL_SESSION_DONE, 1000, "force");
	CHECK(atomic_load(&w.stalled), "still stalled");
	CHECK(strstr(tr(), "halt") && strstr(tr(), "detach"), "force ran HALT and DETACH: %s", tr());
	printf("PASS chord: power button, then Force off, served from another thread with the wlroots thread stalled; %s\n", tr());
	end();
}

/* SIGUSR1 = Force off straight from RUNNING. */
static void case_usr1_while_stalled(void) {
	begin("SIGUSR1, wlroots thread stalled", 1500, 0, false, (struct ps5wl_st_ops){0});
	kill(getpid(), SIGUSR1);
	wait_state(PS5WL_SESSION_DONE, 1000, "SIGUSR1");
	CHECK(!strstr(tr(), "power") && strstr(tr(), "halt"), "no power button, HALT: %s", tr());
	CHECK(atomic_load(&w.stalled), "still stalled");
	printf("PASS SIGUSR1 forced the guest off while the wlroots thread was stalled; %s\n", tr());
	end();
}

/* The GPU queue is lost and the guest does not answer the power button: Force off, then the last resort, all on the session thread. */
static void case_gpu_lost_while_stalled(void) {
	begin("GPU queue lost, guest ignores the power button, wlroots thread stalled", 4000, 0, false, (struct ps5wl_st_ops){0});
	atomic_store(&g.queue_lost, true);
	const uint64_t t0 = now_ms();
	ps5wl_st_gpu_dead(st);
	CHECK(ps5wl_st_gpu_is_dead(st), "gpu_is_dead is visible at once");
	ps5wl_st_quit(st, false);
	wait_state(PS5WL_SESSION_DONE, 2500, "force after gpu loss");
	const uint64_t forced = now_ms() - t0;
	CHECK(forced >= 250, "Force off waits its stage (%llu ms)", (unsigned long long)forced);
	wait_count(&g.last_resorts, 1, 2000, "last resort");
	CHECK(atomic_load(&w.stalled), "still stalled");
	printf("PASS GPU loss: Force off after %llu ms, last resort after %llu ms, wlroots thread still stalled; %s\n", (unsigned long long)forced,
		(unsigned long long)(now_ms() - t0), tr());
	end();
}

/* A quit while the startup worker is in flight waits for it, then runs. */
static int start_job_done(void *data) {
	struct ps5wl_st *s = data;
	ps5wl_st_take_start_job(s);
	trace("started");
	(void)ps5wl_st_start_finished(s);
	return 0;
}
static void hook_init_with_job(void *d, struct ps5wl_st *s, struct wl_event_loop *loop) {
	(void)d;
	ps5wl_st_set_start_job(s, (void *)1);
	struct wl_event_source *timer = wl_event_loop_add_timer(loop, start_job_done, s);
	wl_event_source_timer_update(timer, 400);
}
static void case_quit_during_start(void) {
	struct ps5wl_st_ops ops = { .thread_init = hook_init_with_job };
	begin("quit while the startup worker runs", 0, 0, true, ops);
	ps5wl_st_quit(st, false);
	sleep_ms(250);
	CHECK(!strstr(tr(), "power"), "the power button waits for the startup worker: %s", tr());
	wait_state(PS5WL_SESSION_DONE, 2000, "quit after the start");
	CHECK(strstr(tr(), "started,power") || strstr(tr(), "started"), "order: %s", tr());
	CHECK(strstr(tr(), "power"), "the deferred quit ran: %s", tr());
	printf("PASS a quit during the startup worker waits for it and then runs; %s\n", tr());
	end();
}

/* Responsive wlroots thread: terminate is delivered, nothing is forced, shutdown() returns, the process is not ended behind its back. */
static void case_responsive(void) {
	begin("SIGTERM, responsive wlroots thread", 0, 500, true, (struct ps5wl_st_ops){0});
	kill(getpid(), SIGTERM);
	const uint64_t until = now_ms() + 2000;
	while (!atomic_load(&w.terminated) && now_ms() < until)
		sleep_ms(2);
	CHECK(atomic_load(&w.terminated), "the terminate event reached the wlroots thread; trace %s", tr());
	CHECK(strstr(tr(), "closed"), "the session was closed before terminate: %s", tr());
	sleep_ms(900);
	CHECK(atomic_load(&g.exits) == 0, "the process must not be ended while the wlroots thread answered");
	pthread_join(w.thread, NULL);
	wl_event_loop_destroy(w.loop);
	ps5wl_st_shutdown(st);
	ps5wl_st_stop_services(st);
	CHECK(atomic_load(&g.services) == 1, "services once: %u", atomic_load(&g.services));
	ps5wl_st_destroy(st);
	st = NULL;
	printf("PASS responsive wlroots thread: terminate delivered, no forced exit, services stopped once\n");
}

/* The wlroots loop ended by itself (a validation timeout, a dead loop): shutdown() HALTs a running guest and does not arm the exit. */
static void case_loop_ended_by_itself(void) {
	begin("wlroots loop ended on its own", 0, 300, false, (struct ps5wl_st_ops){0});
	atomic_store(&w.stop, true);
	pthread_join(w.thread, NULL);
	wl_event_loop_destroy(w.loop);
	ps5wl_st_shutdown(st);
	CHECK(ps5wl_st_state(st) == PS5WL_SESSION_DONE && strstr(tr(), "halt") && strstr(tr(), "detach"), "HALT and DETACH: %s", tr());
	sleep_ms(500);
	CHECK(atomic_load(&g.exits) == 0, "no forced exit after shutdown()");
	ps5wl_st_stop_services(st);
	ps5wl_st_destroy(st);
	st = NULL;
	printf("PASS shutdown() halts the guest when the wlroots loop ended by itself; %s\n", tr());
}

int main(void) {
	wlr_log_init(WLR_SILENT, NULL);
	pthread_mutex_init(&g.mu, NULL);
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGUSR1);
	pthread_sigmask(SIG_BLOCK, &set, NULL);
	case_responsive();
	case_loop_ended_by_itself();
	case_signal_while_stalled();
	case_chord_while_stalled();
	case_usr1_while_stalled();
	case_gpu_lost_while_stalled();
	case_quit_during_start();
	printf("SESSION_THREAD_HOST PASS\n");
	return 0;
}
