/*
 * Derived from wlroots 0.20.2 tinywl/tinywl.c.
 * Upstream copyright and MIT license: ../LICENSE (relative to src/).
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdatomic.h>
#include <assert.h>
#include <getopt.h>
#include <fcntl.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/un.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/types/wlr_virtual_pointer_v1.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include <xkbcommon/xkbcommon.h>
#include <stdarg.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include "audio/audio.h"
#include "backend/ps5/keyboard_state.h"
#include "keyroute.h"
#include "quitprompt.h"
#include "build_identity.h"
#include "guest_pointer.h"
#include "guest_cursor_follow.h"
#include "guest_mouse.h"
#include "runtime.h"
#include "session.h"
#include "session_ops.h"
#include "session_thread.h"
#if defined(PS5WL_PS5) && defined(PS5WL_OWN_LOOP)
#include "ps5_loop.h"
#endif
#ifdef PS5WL_PS5
#include "backend/ps5/ps5.h"
#include "backend/ps5/guest_clock.h"
#include "backend/ps5/zc_scanout.h"
#include "backend/ps5/pad_events.h"
#include "backend/ps5/guest_lane.h"
#include "backend/ps5/display_pipe.h"
#include "backend/ps5/dmabuf_ready.h"
#if PS5WL_PF
#include <wlr/types/wlr_shm.h>
void ps5wl_pf_epoll_register(int fd);
#endif
#include "backend/ps5/thread_priority.h"
#include <drm_fourcc.h>
#if defined(PS5WL_SESSION) && PS5WL_SESSION
#include "session_start_async.h"
#include "kernel_copy_sync.h"
#include "lkl_core_abi.h"
int ps5wl_session_virgl_enabled(void); /* authoritative BOOT recipe parser */
#endif
#include <wlr/render/vulkan.h>
#include "ps5wl_vulkan.h"
#include "ps5log.h"
#include "gasp.h"
#include "ps5wl-keymap.h"
#if !PS5WL_VIDEOOUT_ONLY
#include <ps5wl_gpud.h>
#endif
#else
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#endif

#ifdef PS5WL_PS5
#define PS5WL_MARK_CALLBACK(name) PS5_SAFETY_MARK_CALLBACK(name)
#else
#define PS5WL_MARK_CALLBACK(name) ((void)0)
#endif

#if defined(PS5WL_PS5) && !PS5WL_VIDEOOUT_ONLY
/* The guest clock for gpud: guest GL timestamp queries are answered on it. */
static uint64_t gpud_guest_now_ns(void)
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return ps5_guest_clock_measured_ns((uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec);
}
#endif

#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION && !PS5WL_VIDEOOUT_ONLY && defined(LKL_DMEMPOOL_QUERY_BO)
extern int ps5wl_core_ctl(unsigned op, void *args);

static bool venus_direct_available(void)
{
	struct lkl_ctl_dmempool_args a = { .size = sizeof(a), .cmd = LKL_DMEMPOOL_QUERY_BO };
	return ps5wl_core_ctl(LKL_CTL_DMEMPOOL, &a) == 0;
}

static uint64_t venus_direct_register(void *address, uint64_t bytes)
{
	struct lkl_ctl_dmempool_args a = {
		.size = sizeof(a), .cmd = LKL_DMEMPOOL_EXPORT_BO, .va = (uintptr_t)address, .len = bytes,
	};
	const int rc = ps5wl_core_ctl(LKL_CTL_DMEMPOOL, &a);
	if (rc)
		ps5log("gpud venus Direct registration refused bytes=%llu errno=%d why=%u",
			(unsigned long long)bytes, -rc, a.why);
	return rc == 0 ? a.handle : 0;
}

static bool venus_direct_release(uint64_t handle)
{
	struct lkl_ctl_dmempool_args a = { .size = sizeof(a), .cmd = LKL_DMEMPOOL_RELEASE, .handle = handle };
	const int rc = ps5wl_core_ctl(LKL_CTL_DMEMPOOL, &a);
	/* HALT/drop invalidates the generation before the core releases its last
	 * mapping. A stale handle cannot name a new registration. */
	return rc == 0 || rc == -ENOENT;
}
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION && !PS5WL_VIDEOOUT_ONLY && defined(LKL_BALLOON_GET)
extern int ps5wl_core_ctl(unsigned op, void *args);
static int balloon_core_ctl(unsigned op, void *args)
{
    if (op != LKL_CTL_BALLOON)
        return -EINVAL;
    return ps5wl_core_ctl(op, args);
}
#endif

/* For brevity's sake, struct members are annotated where they are used. */
enum tinywl_cursor_mode {
	TINYWL_CURSOR_PASSTHROUGH,
	TINYWL_CURSOR_MOVE,
	TINYWL_CURSOR_RESIZE,
};

/* Builds that can own a guest session: the PS5 session build, and the host build with a session command fixture
 * (compositor/tests/guest-window.py), which runs the same window adoption and focus code. */
#if (defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION) || !defined(PS5WL_PS5)
#define PS5WL_GUEST_WINDOW 1
#endif

struct tinywl_server {
	struct wl_display *wl_display;
	struct wlr_backend *backend;
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;
	struct wlr_compositor *compositor;
	/* Renderer loss (server_renderer_lost): the Vulkan device answered VK_ERROR_DEVICE_LOST. */
	struct wl_listener renderer_lost;
	struct wl_event_source *renderer_recover_timer;
	bool renderer_recovering;            /* a lost renderer is waiting to be replaced: nothing renders meanwhile */
	uint64_t renderer_recover_since_ms;  /* when this loss was seen */
	uint64_t renderer_recoveries[3];     /* times of the last recoveries (budget: RENDERER_RECOVER_MAX per window) */
	unsigned renderer_recovered;         /* losses survived since start */
	/* An unrecoverable GPU loss (server_gpu_dead): the guest is shut down through its own power button, not killed. The state and the clock of the bounded exit live on the session thread. */
	struct wlr_scene *scene;
	struct wlr_scene_output_layout *scene_layout;
#ifdef PS5WL_PS5
	struct ps5_zc_scanout *zc_scanout;
#endif

	struct wlr_xdg_shell *xdg_shell;
	struct wl_listener new_xdg_toplevel;
	struct wl_listener new_xdg_popup;
	struct wl_list toplevels;

	struct wlr_cursor *cursor;
	struct wlr_xcursor_manager *cursor_mgr;
	struct wl_listener cursor_motion;
	struct wl_listener cursor_motion_absolute;
	struct wl_listener cursor_button;
	struct wl_listener cursor_axis;
	struct wl_listener cursor_frame;

	struct wlr_seat *seat;
	struct wl_listener new_input;
	struct wl_listener request_cursor;
	struct wl_listener keyboard_focus_change;
	struct wl_listener pointer_focus_change;
	struct wl_listener request_set_selection;
	struct wl_list keyboards;
	enum tinywl_cursor_mode cursor_mode;
	struct tinywl_toplevel *grabbed_toplevel;
	double grab_x, grab_y;
	struct wlr_box grab_geobox;
	uint32_t resize_edges;

	struct wlr_output_layout *output_layout;
	struct wl_list outputs;
	struct wl_listener new_output;

	/* Protocols nested gamescope (its Wayland backend) requires: wp_presentation (pacing), zwp_relative_pointer_manager_v1 and zwp_pointer_constraints_v1
	 * (mouse look).  It refuses to start when any of them is missing (gamescope src/Backends/WaylandBackend.cpp, Init()). */
	struct wlr_presentation *presentation;
	struct wlr_relative_pointer_manager_v1 *relative_pointer;
	struct wlr_pointer_constraints_v1 *pointer_constraints;
	struct wl_listener new_constraint;
	struct wl_listener constraint_destroy;
	struct wlr_pointer_constraint_v1 *active_constraint;

	/* The session thread (session_thread.c): the guest session, Quit, signals, HALT, the guest-state poll and the exit run there, so they work while this thread is inside a GPU call. */
	struct ps5wl_st *st;
	/* The same pointer when a guest session is configured (NULL: plain compositor). Only ever passed to ps5wl_st_*. */
	struct ps5wl_st *session;
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
	struct ps5wl_session_start_job *session_start_job; /* session thread only */
	long session_start_normal_deadline;                /* session thread only */
	struct wl_event_source *guest_log_timer; /* on the session thread's loop: drains the guest's core ring without blocking BOOT's worker */
	struct wl_listener guest_cursor_virtual_pointer;
	struct wl_list guest_cursor_devices;
#endif
#ifdef PS5WL_GUEST_WINDOW
	bool pad_input_booted; /* the guest is up: set by the main-loop completion of async BOOT (PS5) / the synchronous start (host) */
	struct ps5wl_guest_pointer guest_input;
	struct ps5wl_cursor_follow cursor_follow;   /* native positions the visible cursor already shows (guest_cursor_follow.h); host fixtures only */
#endif
	struct ps5wl_quit_prompt *quit_prompt;
	const char *core_app_id;    /* xdg app_id of the guest's display surface */
	#ifndef PS5WL_PS5
	struct wl_listener virtual_keyboard;
	struct wl_listener virtual_pointer;
	#endif
};

struct tinywl_output {
	struct wl_list link;
	struct tinywl_server *server;
	struct wlr_output *wlr_output;
	struct wl_listener frame;
	struct wl_listener request_state;
	struct wl_listener destroy;
	bool frame_done_deferred; /* output_frame left the frame callbacks to server_render_done (PS5) */
};

struct tinywl_toplevel {
	struct wl_list link;
	struct tinywl_server *server;
	struct wlr_xdg_toplevel *xdg_toplevel;
	struct wlr_scene_tree *scene_tree;
	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener commit;
	struct wl_listener destroy;
	struct wl_listener request_move;
	struct wl_listener request_resize;
	struct wl_listener request_maximize;
	struct wl_listener request_fullscreen;
	unsigned commits;
	bool fullscreen;
	bool listed; /* in server->toplevels: set at map, or at the initial commit of the guest's (never mapped) window */
	struct wlr_box restore_geometry;
};
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
struct guest_cursor_device {
	struct wl_list link;
	struct tinywl_server *server;
	struct wl_client *client;
	double x, y; /* last core position, including before its toplevel maps */
	bool have_position;
	struct wl_listener motion_absolute;
	struct wl_listener destroy;
};
#endif

struct tinywl_popup {
	struct wlr_xdg_popup *xdg_popup;
	struct wl_listener commit;
	struct wl_listener destroy;
};

struct tinywl_keyboard {
	struct wl_list link;
	struct tinywl_server *server;
	struct wlr_keyboard *wlr_keyboard;
	struct ps5wl_key_state delivered;
	struct xkb_state *delivered_xkb;

	struct wl_listener modifiers;
	struct wl_listener key;
	struct wl_listener destroy;
};

static void server_publish_input_route(struct tinywl_server *server);

#ifdef PS5WL_GUEST_WINDOW
static bool is_core_toplevel(const struct tinywl_toplevel *toplevel) {
	const char *app_id = toplevel->xdg_toplevel->app_id;
	const char *core_app_id = toplevel->server->core_app_id;
	return app_id != NULL && core_app_id != NULL && strcmp(app_id, core_app_id) == 0;
}
#endif

static struct wlr_keyboard_modifiers delivered_modifiers(struct tinywl_keyboard *keyboard) {
	struct wlr_keyboard_modifiers mods = {0};
	if (keyboard->delivered_xkb == NULL) return mods;
	mods.depressed = xkb_state_serialize_mods(keyboard->delivered_xkb, XKB_STATE_MODS_DEPRESSED);
	mods.latched = xkb_state_serialize_mods(keyboard->delivered_xkb, XKB_STATE_MODS_LATCHED);
	mods.locked = xkb_state_serialize_mods(keyboard->delivered_xkb, XKB_STATE_MODS_LOCKED);
	mods.group = xkb_state_serialize_layout(keyboard->delivered_xkb, XKB_STATE_LAYOUT_EFFECTIVE);
	return mods;
}

static void keyboard_deliver_release(void *data, uint32_t code) {
	struct tinywl_keyboard *keyboard = data;
	struct wlr_seat *seat = keyboard->server->seat;
	wlr_seat_set_keyboard(seat, keyboard->wlr_keyboard);
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
#ifdef PS5WL_PS5
	ps5_guest_clock_from_host_timespec(&ts);
#endif
	uint32_t time_ms = (uint32_t)((uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
	wlr_seat_keyboard_notify_key(seat, time_ms, code, WL_KEYBOARD_KEY_STATE_RELEASED);
	if (keyboard->delivered_xkb)
		xkb_state_update_key(keyboard->delivered_xkb, code + 8, XKB_KEY_UP);
}

static void keyboard_release_all(struct tinywl_server *server) {
	struct tinywl_keyboard *keyboard;
	wl_list_for_each(keyboard, &server->keyboards, link) {
		ps5wl_key_state_release_all(&keyboard->delivered, keyboard_deliver_release, keyboard);
		struct wlr_keyboard_modifiers mods = delivered_modifiers(keyboard);
		if (server->seat->keyboard_state.keyboard == keyboard->wlr_keyboard)
			wlr_seat_keyboard_notify_modifiers(server->seat, &mods);
	}
}

static void keyboard_discard_release(void *data, uint32_t code) {
	struct tinywl_keyboard *keyboard = data;
	if (keyboard->delivered_xkb)
		xkb_state_update_key(keyboard->delivered_xkb, code + 8, XKB_KEY_UP);
}

static void keyboard_focus_changed(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("keyboard_focus");
	struct tinywl_server *server = wl_container_of(listener, server, keyboard_focus_change);
	struct wlr_seat_keyboard_focus_change_event *event = data;
	if (event->old_surface == event->new_surface) return;
	/* An unmap can clear focus outside focus_toplevel. The old client has
	 * already received leave; never send its releases to the new client. */
	struct tinywl_keyboard *keyboard;
	wl_list_for_each(keyboard, &server->keyboards, link)
		ps5wl_key_state_release_all(&keyboard->delivered, keyboard_discard_release, keyboard);
}

static void focus_toplevel(struct tinywl_toplevel *toplevel) {
	/* Note: this function only deals with keyboard focus. */
	if (toplevel == NULL) {
		return;
	}
	struct tinywl_server *server = toplevel->server;
#ifdef PS5WL_GUEST_WINDOW
	/* The guest owns the desktop in a session: a later native diagnostic
	 * window must not cover its presenter or take its keyboard focus. */
	if (server->session != NULL && !is_core_toplevel(toplevel)) {
		struct tinywl_toplevel *core;
		wl_list_for_each(core, &server->toplevels, link)
			if (is_core_toplevel(core)) {
				toplevel = core;
				break;
			}
	}
	bool raise_scene = server->session == NULL || !is_core_toplevel(toplevel) ||
		server->quit_prompt == NULL ||
		!ps5wl_quit_prompt_visible(server->quit_prompt);
	if (server->session != NULL && is_core_toplevel(toplevel) && raise_scene)
		wlr_scene_node_raise_to_top(&toplevel->scene_tree->node);
#endif
	struct wlr_seat *seat = server->seat;
	struct wlr_surface *prev_surface = seat->keyboard_state.focused_surface;
	struct wlr_surface *surface = toplevel->xdg_toplevel->base->surface;
	if (prev_surface == surface) {
		/* Don't re-focus an already focused surface. */
		return;
	}
	if (prev_surface) keyboard_release_all(server);
	if (prev_surface) {
		/*
		 * Deactivate the previously focused surface. This lets the client know
		 * it no longer has focus and the client will repaint accordingly, e.g.
		 * stop displaying a caret.
		 */
		struct wlr_xdg_toplevel *prev_toplevel =
			wlr_xdg_toplevel_try_from_wlr_surface(prev_surface);
		if (prev_toplevel != NULL) {
			wlr_xdg_toplevel_set_activated(prev_toplevel, false);
		}
	}
	struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(seat);
	if (keyboard == NULL && !wl_list_empty(&server->keyboards)) {
		/* The seat lost its current keyboard (destroyed) while another one exists: the new focus still needs wl_keyboard.enter. */
		struct tinywl_keyboard *any = wl_container_of(server->keyboards.next, any, link);
		keyboard = any->wlr_keyboard;
		wlr_seat_set_keyboard(seat, keyboard);
	}
	/* Keep a visible Quit prompt above the fullscreen guest surface. */
#ifdef PS5WL_GUEST_WINDOW
	if (raise_scene)
#endif
		wlr_scene_node_raise_to_top(&toplevel->scene_tree->node);
	wl_list_remove(&toplevel->link);
	wl_list_insert(&server->toplevels, &toplevel->link);
	/* Activate the new surface */
	wlr_xdg_toplevel_set_activated(toplevel->xdg_toplevel, true);
	/*
	 * Tell the seat to have the keyboard enter this surface. wlroots will keep
	 * track of this and automatically send key events to the appropriate
	 * clients without additional work on your part.
	 */
	if (keyboard != NULL) {
		/* The new client must not inherit an old client's physical downs. */
		struct tinywl_keyboard *entry;
		struct wlr_keyboard_modifiers mods = keyboard->modifiers;
		wl_list_for_each(entry, &server->keyboards, link)
			if (entry->wlr_keyboard == keyboard &&
					ps5wl_key_state_suppressed(&entry->delivered))
				mods = delivered_modifiers(entry);
		wlr_seat_keyboard_notify_enter(seat, surface, NULL, 0, &mods);
	}
	server_publish_input_route(server);
}

/* Focus the next toplevel: the keyboard's Logo+Tab, and the same chord when the input thread took it from the guest's keyboard
 * (backend/ps5/guest_lane.h hands it over through ps5_input_hooks.key_action). */
static void server_cycle_focus(struct tinywl_server *server) {
	if (wl_list_length(&server->toplevels) < 2)
		return;
	struct tinywl_toplevel *next_toplevel = wl_container_of(server->toplevels.prev, next_toplevel, link);
	focus_toplevel(next_toplevel);
}

static void keyboard_handle_modifiers(
		struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("keyboard_modifiers");
	/* This event is raised when a modifier key, such as shift or alt, is
	 * pressed. We simply communicate this to the client. */
	struct tinywl_keyboard *keyboard =
		wl_container_of(listener, keyboard, modifiers);
	/*
	 * A seat can only have one keyboard, but this is a limitation of the
	 * Wayland protocol - not wlroots. We assign all connected keyboards to the
	 * same seat. You can swap out the underlying wlr_keyboard like this and
	 * wlr_seat handles this transparently.
	 */
	wlr_seat_set_keyboard(keyboard->server->seat, keyboard->wlr_keyboard);
	/* wlroots also updates XKB for swallowed keys after their event. */
	struct wlr_keyboard_modifiers mods = delivered_modifiers(keyboard);
	bool modal = keyboard->server->quit_prompt &&
		ps5wl_quit_prompt_visible(keyboard->server->quit_prompt);
	wlr_seat_keyboard_notify_modifiers(keyboard->server->seat,
		modal || ps5wl_key_state_suppressed(&keyboard->delivered) ?
			&mods : &keyboard->wlr_keyboard->modifiers);
}

#ifdef PS5WL_PS5
/* Every wl_display_terminate linked into this executable (ours, wlroots', libwayland's when static) goes through this wrapper
 * (-Wl,--wrap=wl_display_terminate), so an exit of wl_display_run always names its caller.  The caller's address is shown as
 * module + offset; a run that returns with the count still 0 was ended by something that does not call it. */
extern void __real_wl_display_terminate(struct wl_display *display);
static atomic_uint terminate_calls;
#ifdef PS5WL_OWN_LOOP
static atomic_bool loop_quit;      /* set by every terminate call; the compositor's own loop (run_event_loop) ends on it */
#endif
void __wrap_wl_display_terminate(struct wl_display *display) {
	void *caller = __builtin_return_address(0);
	Dl_info info;
	unsigned n = atomic_fetch_add(&terminate_calls, 1) + 1;
	if (dladdr(caller, &info) && info.dli_fname)
		ps5log("wl_display_terminate call #%u from %p (%s+0x%lx)", n, caller, info.dli_fname,
			(unsigned long)((char *)caller - (char *)info.dli_fbase));
	else
		ps5log("wl_display_terminate call #%u from %p (no module)", n, caller);
#ifdef PS5WL_OWN_LOOP
	atomic_store(&loop_quit, true);
#endif
	__real_wl_display_terminate(display);
}

#ifdef PS5WL_OWN_LOOP
/* wl_display_run replacement (see ps5_loop.h): libwayland's loop returns silently when wl_event_loop_dispatch fails. */
static void loop_flush(void *display) { wl_display_flush_clients(display); }
static int loop_dispatch(void *display) {
#if PS5WL_PF
	ps5pf_thread_cpu_tick("comp-main");
#endif
	PDISP_LOOP_ITER();
	return wl_event_loop_dispatch(wl_display_get_event_loop(display), -1);
}
static bool loop_fd_alive(void *display) { return fcntl(wl_event_loop_get_fd(wl_display_get_event_loop(display)), F_GETFD) >= 0; }
static void loop_backoff(void *display, unsigned ms) {
	(void)display;
	struct timespec ts = { .tv_sec = 0, .tv_nsec = (long)ms * 1000000L };
	nanosleep(&ts, NULL);
}
static enum ps5_loop_end run_event_loop(struct wl_display *display) {
	const struct ps5_loop_ops ops = { display, loop_flush, loop_dispatch, loop_fd_alive, loop_backoff };
	return ps5_loop_run(&ops, &loop_quit);
}
#endif
#endif

static struct ps5wl_session_result session_result = { .reason = "startup_error" };
static bool session_result_written;

static void write_session_result(void) {
	if (session_result_written)
		return;
	session_result_written = true;
	int rc = ps5wl_runtime_write_result(&session_result, ps5wl_donated_mib, ps5wl_boot_mib);
	if (rc)
		wlr_log(WLR_ERROR, "cannot write session result %s: %s",
			ps5wl_runtime.result_path, strerror(-rc));
}

/* Quit first offers the guest its own power-button policy. Only an explicit Force off HALTs a still-running guest. The state machine runs on the session
 * thread (session_thread.c); this only posts the request, so it never waits for it and is safe from any thread. */
static void server_quit(struct tinywl_server *server, bool force) {
	if (server->st != NULL) {
		ps5wl_st_quit(server->st, force);
		return;
	}
	wl_display_terminate(server->wl_display);
}

#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
static int guest_log_tick(void *data) {
	struct tinywl_server *server = data;
	if (server->session != NULL && ps5wl_session_log_ready())
		ps5wl_session_diag_request();
	if (server->guest_log_timer != NULL)
		wl_event_source_timer_update(server->guest_log_timer, 1000);
	return 0;
}
#endif

#ifdef PS5WL_GUEST_WINDOW
static void guest_cursor_reenter(struct tinywl_server *server);
#endif
static void server_restore_pointer(struct tinywl_server *server);
static void reset_cursor_mode(struct tinywl_server *server);

#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
/* The startup worker's completion. Runs on the session thread, never on the wlroots thread: what the wlroots side has to do about a booted guest
 * is posted as PS5WL_ST_EV_STARTED (session_thread_events). */
static void session_start_finished(void *data, int result) {
	struct tinywl_server *server = data;
	struct ps5wl_st *st = server->st;
	struct ps5wl_session_start_job *job = ps5wl_st_take_start_job(st);
	server->session_start_job = NULL;
	ps5wl_session_start_job_destroy(job); /* worker completed before callback */
	bool deferred_exit = ps5_safety_phase_end(server->session_start_normal_deadline);
	if (result < 0) {
		/* The PS5 session has no software fallback (zero-copy route, no
		 * llvmpipe guest, no plain compositor standing in for the guest): a
		 * refused BOOT (RAMMAP self-test, zero-copy gate, ...) ends the run
		 * after the session has HALTed and returned its memory. */
		wlr_log(WLR_ERROR, "guest session did not start (result=%d): failing closed, leaving the compositor", result);
		ps5log("session start FAILED result=%d: failing closed; leaving the compositor", result);
		ps5wl_st_end(st);
		return;
	}
	ps5wl_st_post_event(st, PS5WL_ST_EV_STARTED);
	ps5wl_session_log_booted();
	if (deferred_exit) {
		wlr_log(WLR_ERROR, "guest session startup deadline reached; halting after BOOT worker returned");
		ps5wl_st_quit_local(st, true);
		return;
	}
	if (ps5wl_st_start_finished(st))
		return;
	/* No native client autostart races the loader's stock-vector snapshot. */
	ps5_autostart();
	ps5wl_session_watch(ps5wl_st_session(st));
}
#endif

/* The session thread's events, on the wlroots thread. */
static int session_thread_events(int fd, uint32_t mask, void *data) {
	PS5WL_MARK_CALLBACK("session_thread_events");
	struct tinywl_server *server = data;
	(void)fd;
	(void)mask;
	const unsigned events = ps5wl_st_take_events(server->st);
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
	if (events & PS5WL_ST_EV_STARTED) {
		server->pad_input_booted = true;
		server_publish_input_route(server);
		guest_cursor_reenter(server);
	}
	if (events & PS5WL_ST_EV_STATE)
		server_publish_input_route(server);   /* the session state changed (it does so without a wlroots callback): who owns the native input */
#endif
	if (events & PS5WL_ST_EV_TERMINATE) {
		ps5wl_st_main_acked(server->st);
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
		server->pad_input_booted = false;
		server_publish_input_route(server);
#endif
		wlr_log(WLR_INFO, "session thread asked the compositor to leave");
#ifdef PS5WL_PS5
		ps5log("session thread: terminate request; wl_display_terminate request begin");
#endif
		wl_display_terminate(server->wl_display);
#ifdef PS5WL_PS5
		ps5log("wl_display_terminate request returned (session thread)");
#endif
	}
	return 0;
}

/* The prompt is modal and owns the pointer while it is up: no client keeps a pointer focus, constraint (lock/confine) or
 * half-finished move/resize, and the guest has no button down. server_hide_quit_prompt hands all of it back. */
static void server_show_quit_prompt(struct tinywl_server *server) {
	if (server->quit_prompt == NULL) {
		server_quit(server, false);     /* no overlay available: do not strand the user */
		return;
	}
	wlr_log(WLR_INFO, "quit prompt shown");
	keyboard_release_all(server);
	ps5wl_quit_prompt_show(server->quit_prompt, server->session != NULL,
		server->session != NULL && ps5wl_st_state(server->session) == PS5WL_SESSION_POWERING_OFF);
	reset_cursor_mode(server);
	wlr_seat_pointer_clear_focus(server->seat);
	wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
	server_publish_input_route(server);
}

/* Every way out of the prompt (confirm, force, cancel, pad confirm) goes through here, so the pointer always returns to the guest
 * or to the surface under the cursor, whatever the session does next (a refused or ignored power button leaves the guest running). */
static void server_hide_quit_prompt(struct tinywl_server *server) {
	ps5wl_quit_prompt_hide(server->quit_prompt);
	server_restore_pointer(server);
	server_publish_input_route(server);
}

static bool quit_prompt_modal(void *data) {
	struct tinywl_server *server = data;

	return server->quit_prompt != NULL && ps5wl_quit_prompt_visible(server->quit_prompt);
}

#ifdef PS5WL_PS5   /* the DualSense hooks (backend/ps5/input.c) */
static void quit_prompt_request(void *data) {
	PS5WL_MARK_CALLBACK("quit_prompt_request");
	struct tinywl_server *server = data;

	/* Options+Share while modal confirms Shut down; Square explicitly forces off. */
	if (quit_prompt_modal(server)) {
		server_quit(server, false);
		server_hide_quit_prompt(server);
		return;
	}
	server_show_quit_prompt(server);
}

/* The guest owns the keyboard and the input thread took a key press the compositor reserves from it (guest_lane.h): the same two
 * actions keyboard_handle_key performs for a key that arrived through the compositor's own keyboard device. */
static void ps5_input_key_action(void *data, unsigned chords) {
	PS5WL_MARK_CALLBACK("input_key_action");
	struct tinywl_server *server = data;

	if (chords & PS5WL_LANE_CHORD_QUIT)
		server_show_quit_prompt(server);
	else if (chords & PS5WL_LANE_CHORD_CYCLE)
		server_cycle_focus(server);
}
#endif

static bool focused_is_core(struct tinywl_server *server) {
	struct wlr_surface *focused = server->seat->keyboard_state.focused_surface;
	struct wlr_xdg_toplevel *toplevel;

	if (focused == NULL || server->core_app_id == NULL) {
		return false;
	}
	toplevel = wlr_xdg_toplevel_try_from_wlr_surface(focused);
	return toplevel != NULL && toplevel->app_id != NULL && strcmp(toplevel->app_id, server->core_app_id) == 0;
}
#ifdef PS5WL_GUEST_WINDOW
static struct tinywl_toplevel *guest_core_toplevel(struct tinywl_server *server) {
	struct tinywl_toplevel *toplevel;
	wl_list_for_each(toplevel, &server->toplevels, link)
		if (is_core_toplevel(toplevel))
			return toplevel;
	return NULL;
}

static bool guest_cursor_owned(struct tinywl_server *server) {
	return server->pad_input_booted && server->session != NULL &&
		ps5wl_session_guest_alive(ps5wl_st_state(server->session)) &&
		!quit_prompt_modal(server) && focused_is_core(server) &&
		guest_core_toplevel(server) != NULL;
}

#endif

#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
static bool ps5_pad_guest_running(void *data) {
	struct tinywl_server *server = data;
	return server->pad_input_booted && server->session != NULL &&
		ps5wl_session_guest_alive(ps5wl_st_state(server->session));
}

static bool ps5_pad_guest_ready(void *data) {
	struct tinywl_server *server = data;
	return ps5_pad_guest_running(data) && !quit_prompt_modal(server) && focused_is_core(server);
}

/* The native keyboard, mouse and DualSense reach the guest from the input thread (backend/ps5/guest_lane.h): raw key edges, raw counts /
 * buttons / wheel into the core's virtio mouse (LKL_INPUT_MOUSE), pad reports and presence, one ctl call per virtio-input frame, without
 * the compositor loop and without the guest's Wayland connection (the core's single GPU worker).  No wl_pointer motion toward the guest
 * toplevel and no position of ours that the guest's cursor feedback could disturb; the visible cursor is the guest's own MOVE_CURSOR
 * (guest_cursor_device_motion_absolute).  These three run on the INPUT thread: they read nothing of the server's. */
static int ps5_lane_post(unsigned kind, const struct ps5wl_pad_event *events, unsigned count) {
	static unsigned failures;
	const int rc = ps5wl_session_post_input(kind, events, count);

	if (rc < 0 && failures++ < 8)
		wlr_log(WLR_ERROR, "guest input: post of %u events to kind %u failed: %d", count, kind, rc);
	return rc;
}

static int ps5_lane_pad_present(unsigned slot, bool connected) {
	return ps5wl_session_pad_present(slot, connected);
}

static int ps5_lane_pad_rumble(struct ps5wl_pad_rumble *rumble) {
	return ps5wl_session_pad_rumble(rumble);
}

/* The compositor loop tells the input thread who owns the native input.  Called wherever one of the inputs of that decision changes
 * (focus, the quit prompt, the session, the toplevel list) and on a timer for the session state, which changes without a callback. */
static void server_publish_input_route(struct tinywl_server *server) {
	const struct ps5_input_route route = {
		.running = ps5_pad_guest_running(server),
		.pointer = guest_cursor_owned(server),
		.keyboard = guest_cursor_owned(server),
		.pad = ps5_pad_guest_ready(server),
		.toplevels = (unsigned)wl_list_length(&server->toplevels),
	};

	ps5_input_set_route(&route);
}

#else
static void server_publish_input_route(struct tinywl_server *server) {
	(void)server;
}
#endif

static uint32_t key_mods(uint32_t wlr_modifiers) {
	return ((wlr_modifiers & WLR_MODIFIER_CTRL) ? KR_MOD_CTRL : 0) |
		((wlr_modifiers & WLR_MODIFIER_ALT) ? KR_MOD_ALT : 0) |
		((wlr_modifiers & WLR_MODIFIER_LOGO) ? KR_MOD_LOGO : 0);
}

static uint32_t delivered_key_mods(struct tinywl_keyboard *keyboard) {
	struct xkb_state *state = keyboard->delivered_xkb;
	return (xkb_state_mod_name_is_active(state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0 ? KR_MOD_CTRL : 0) |
		(xkb_state_mod_name_is_active(state, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0 ? KR_MOD_ALT : 0) |
		(xkb_state_mod_name_is_active(state, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0 ? KR_MOD_LOGO : 0);
}

static void keyboard_handle_key(
		struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("keyboard_key");
	/* This event is raised when a key is pressed or released. */
	struct tinywl_keyboard *keyboard =
		wl_container_of(listener, keyboard, key);
	struct tinywl_server *server = keyboard->server;
	struct wlr_keyboard_key_event *event = data;
	struct wlr_seat *seat = server->seat;

	/* Translate libinput keycode -> xkbcommon */
	uint32_t keycode = event->keycode + 8;
	/* Get a list of keysyms based on the keymap for this keyboard */
	const xkb_keysym_t *syms;
	int nsyms = xkb_state_key_get_syms(
			keyboard->wlr_keyboard->xkb_state, keycode, &syms);

	bool handled = false;
	uint32_t modifiers = wlr_keyboard_get_modifiers(keyboard->wlr_keyboard);

	if (server->quit_prompt != NULL && ps5wl_quit_prompt_visible(server->quit_prompt)) {
		/* Modal presses answer the prompt; a client down still requires its
		 * paired release even if the prompt became visible mid-event. */
		if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
			enum ps5wl_prompt_key answer = PS5WL_PROMPT_NONE;

			for (int i = 0; i < nsyms && answer == PS5WL_PROMPT_NONE; i++) {
				answer = ps5wl_prompt_key(syms[i]);
			}
			if (answer == PS5WL_PROMPT_CONFIRM) {
				wlr_log(WLR_INFO, "quit prompt confirmed");
				server_quit(server, false);
				server_hide_quit_prompt(server);
			} else if (answer == PS5WL_PROMPT_FORCE && server->session != NULL) {
				wlr_log(WLR_INFO, "quit prompt force off");
				server_quit(server, true);
				server_hide_quit_prompt(server);
			} else if (answer == PS5WL_PROMPT_CANCEL) {
				wlr_log(WLR_INFO, "quit prompt cancelled");
				server_hide_quit_prompt(server);
			}
		}
		/* An answer may hide the modal; its key still belongs to the prompt. */
		if (ps5wl_key_state_route(&keyboard->delivered, event->keycode,
				event->state == WL_KEYBOARD_KEY_STATE_PRESSED, true))
			keyboard_deliver_release(keyboard, event->keycode);
		return;
	}
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
	if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED && guest_cursor_owned(server)) {
		/* The guest's keyboard is the input thread's (guest_lane.h).  A press that was queued for the compositor before the route moved to
		 * the guest is dropped, and its release with it: delivered to the guest from here, the lane would never see it released. */
		(void)ps5wl_key_state_route(&keyboard->delivered, event->keycode, true, true);
		return;
	}
#endif
	if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		for (int i = 0; i < nsyms && !handled; i++) {
			struct ps5wl_key_event route = {
				.mods = ps5wl_key_state_suppressed(&keyboard->delivered) ?
					delivered_key_mods(keyboard) : key_mods(modifiers),
				.keysym = syms[i],
				.keycode = event->keycode,
				.toplevels = wl_list_length(&server->toplevels),
				.core_focused = focused_is_core(server),
			};

			switch (ps5wl_key_route(&route)) {
			case PS5WL_KEY_QUIT_PROMPT:
				server_show_quit_prompt(server);
				handled = true;
				break;
			case PS5WL_KEY_CYCLE_FOCUS: {
				/* Cycle to the next toplevel */
				server_cycle_focus(server);
				handled = true;
				break;
			}
			case PS5WL_KEY_PASS:
				break;
			}
		}
	}
#if defined(PS5WL_PS5) && PS5WL_LOG_VERBOSE
	if ((event->keycode == 60 || event->keycode == 99) &&
			(modifiers & WLR_MODIFIER_ALT))
		ps5log("input route Alt+%s evdev=%u state=%u handled=%u guest_focus=%u",
			event->keycode == 99 ? "SysRq" : "F2", event->keycode,
			event->state, handled, focused_is_core(server));
#endif

	if (ps5wl_key_state_route(&keyboard->delivered, event->keycode,
			event->state == WL_KEYBOARD_KEY_STATE_PRESSED,
			handled || seat->keyboard_state.focused_surface == NULL)) {
		wlr_seat_set_keyboard(seat, keyboard->wlr_keyboard);
		wlr_seat_keyboard_notify_key(seat, event->time_msec,
			event->keycode, event->state);
		if (keyboard->delivered_xkb)
			xkb_state_update_key(keyboard->delivered_xkb, keycode,
				event->state == WL_KEYBOARD_KEY_STATE_PRESSED ? XKB_KEY_DOWN : XKB_KEY_UP);
	}
}

static void keyboard_handle_destroy(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("keyboard_destroy");
	/* This event is raised by the keyboard base wlr_input_device to signal
	 * the destruction of the wlr_keyboard. It will no longer receive events
	 * and should be destroyed.
	 */
	struct tinywl_keyboard *keyboard =
		wl_container_of(listener, keyboard, destroy);
	ps5wl_key_state_release_all(&keyboard->delivered, keyboard_deliver_release, keyboard);
	if (keyboard->server->seat->keyboard_state.keyboard == keyboard->wlr_keyboard) {
		struct wlr_keyboard_modifiers mods = delivered_modifiers(keyboard);
		wlr_seat_keyboard_notify_modifiers(keyboard->server->seat, &mods);
	}
	wl_list_remove(&keyboard->modifiers.link);
	wl_list_remove(&keyboard->key.link);
	wl_list_remove(&keyboard->destroy.link);
	wl_list_remove(&keyboard->link);
	xkb_state_unref(keyboard->delivered_xkb);
	free(keyboard);
}

static void server_new_keyboard(struct tinywl_server *server,
		struct wlr_input_device *device) {
	struct wlr_keyboard *wlr_keyboard = wlr_keyboard_from_input_device(device);

	struct tinywl_keyboard *keyboard = calloc(1, sizeof(*keyboard));
	keyboard->server = server;
	keyboard->wlr_keyboard = wlr_keyboard;
#ifdef PS5WL_PS5
	ps5log("keyboard %s creating XKB context", device->name);
#endif

#ifdef PS5WL_PS5
	/* The embedded keymap is fully expanded; console include directories do
	 * not exist. xkb_context_new otherwise rejects missing default paths. */
	struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_DEFAULT_INCLUDES);
#else
	struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
#endif
	if (!context) {
		wlr_log(WLR_ERROR, "Failed to initialize keyboard XKB context");
#ifdef PS5WL_PS5
		ps5_safety_close();
		ps5_process_exit(1);
#else
		exit(EXIT_FAILURE);
#endif
	}
#ifdef PS5WL_PS5
	ps5log("keyboard XKB context=%p; compiling embedded keymap", (void *)context);
#endif
#ifdef PS5WL_PS5
	struct xkb_keymap *keymap = xkb_keymap_new_from_string(context, ps5wl_keymap,
		XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
#else
	struct xkb_keymap *keymap = wlr_keyboard->keymap ?
		xkb_keymap_ref(wlr_keyboard->keymap) :
		xkb_keymap_new_from_names(context, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
#endif
#ifdef PS5WL_PS5
	ps5log("keyboard embedded keymap=%p; assigning wlroots keymap", (void *)keymap);
#endif
	if (!keymap || !wlr_keyboard_set_keymap(wlr_keyboard, keymap)) {
		wlr_log(WLR_ERROR, "Failed to initialize keyboard keymap");
#ifdef PS5WL_PS5
		ps5_safety_close();
		ps5_process_exit(1);
#else
		exit(EXIT_FAILURE);
#endif
	}
	keyboard->delivered_xkb = xkb_state_new(wlr_keyboard->keymap);
	if (!keyboard->delivered_xkb) {
		wlr_log(WLR_ERROR, "Failed to initialize delivered keyboard XKB state");
#ifdef PS5WL_PS5
		ps5_safety_close();
		ps5_process_exit(1);
#else
		exit(EXIT_FAILURE);
#endif
	}
	xkb_keymap_unref(keymap);
	xkb_context_unref(context);
	wlr_keyboard_set_repeat_info(wlr_keyboard, 25, 600);

	/* Here we set up listeners for keyboard events. */
	keyboard->modifiers.notify = keyboard_handle_modifiers;
	wl_signal_add(&wlr_keyboard->events.modifiers, &keyboard->modifiers);
	keyboard->key.notify = keyboard_handle_key;
	wl_signal_add(&wlr_keyboard->events.key, &keyboard->key);
	keyboard->destroy.notify = keyboard_handle_destroy;
	wl_signal_add(&device->events.destroy, &keyboard->destroy);

	wlr_seat_set_keyboard(server->seat, keyboard->wlr_keyboard);

	/* And add the keyboard to our list of keyboards */
	wl_list_insert(&server->keyboards, &keyboard->link);
#ifdef PS5WL_GUEST_WINDOW
	/* A keyboard that appears after the guest window was adopted (hot-plug) must find it focused:
	 * focus_toplevel() could not send wl_keyboard.enter without a keyboard. */
	if (server->session != NULL && server->seat->keyboard_state.focused_surface == NULL) {
		struct tinywl_toplevel *guest;
		wl_list_for_each(guest, &server->toplevels, link)
			if (is_core_toplevel(guest)) {
				focus_toplevel(guest);
				break;
			}
	}
#endif
}

static void server_new_pointer(struct tinywl_server *server,
		struct wlr_input_device *device) {
	/* We don't do anything special with pointers. All of our pointer handling
	 * is proxied through wlr_cursor. On another compositor, you might take this
	 * opportunity to do libinput configuration on the device to set
	 * acceleration, etc. */
	wlr_cursor_attach_input_device(server->cursor, device);
}

static void server_new_input(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("new_input");
	(void)data;
	/* This event is raised by the backend when a new input device becomes
	 * available. */
	struct tinywl_server *server =
		wl_container_of(listener, server, new_input);
	struct wlr_input_device *device = data;
	switch (device->type) {
	case WLR_INPUT_DEVICE_KEYBOARD:
		server_new_keyboard(server, device);
		break;
	case WLR_INPUT_DEVICE_POINTER:
		server_new_pointer(server, device);
		break;
	default:
		break;
	}
	/* We need to let the wlr_seat know what our capabilities are, which is
	 * communiciated to the client. In TinyWL we always have a cursor, even if
	 * there are no pointer devices, so we always include that capability. */
	uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
	if (!wl_list_empty(&server->keyboards)) {
		caps |= WL_SEAT_CAPABILITY_KEYBOARD;
	}
	wlr_seat_set_capabilities(server->seat, caps);
}

static void seat_request_cursor(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("seat_set_cursor");
	struct tinywl_server *server = wl_container_of(
			listener, server, request_cursor);
	/* This event is raised by the seat when a client provides a cursor image */
	struct wlr_seat_pointer_request_set_cursor_event *event = data;
	struct wlr_seat_client *focused_client =
		server->seat->pointer_state.focused_client;
	/* This can be sent by any client, so we check to make sure this one is
	 * actually has pointer focus first. */
	if (focused_client == event->seat_client) {
		/* Once we've vetted the client, we can tell the cursor to use the
		 * provided surface as the cursor image. It will set the hardware cursor
		 * on the output that it's currently on and continue to do so as the
		 * cursor moves between outputs. */
		wlr_cursor_set_surface(server->cursor, event->surface,
				event->hotspot_x, event->hotspot_y);
	}
}

/* ---- pointer constraints: at most one active constraint, the one of the surface that has pointer focus ---- */

static void constraint_destroyed(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("constraint_destroy");
	struct tinywl_server *server = wl_container_of(listener, server, constraint_destroy);

	(void)data;
	wl_list_remove(&server->constraint_destroy.link);
	wl_list_init(&server->constraint_destroy.link);
	server->active_constraint = NULL;
}

static void set_active_constraint(struct tinywl_server *server, struct wlr_pointer_constraint_v1 *constraint) {
	struct wlr_pointer_constraint_v1 *old = server->active_constraint;

	if (old == constraint) {
		return;
	}
	if (old != NULL) {
		wl_list_remove(&server->constraint_destroy.link);       /* deactivating a one-shot constraint destroys it: we must not hear about that */
		wl_list_init(&server->constraint_destroy.link);
		server->active_constraint = NULL;
		wlr_pointer_constraint_v1_send_deactivated(old);
	}
	if (constraint != NULL) {
		server->active_constraint = constraint;
		server->constraint_destroy.notify = constraint_destroyed;
		wl_signal_add(&constraint->events.destroy, &server->constraint_destroy);
		wlr_pointer_constraint_v1_send_activated(constraint);
	}
}

static void constraint_follow_focus(struct tinywl_server *server, struct wlr_surface *focused) {
	struct wlr_pointer_constraint_v1 *constraint = focused == NULL ? NULL :
		wlr_pointer_constraints_v1_constraint_for_surface(server->pointer_constraints, focused, server->seat);

	set_active_constraint(server, constraint);
}

static void server_new_constraint(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("new_constraint");
	struct tinywl_server *server = wl_container_of(listener, server, new_constraint);
	struct wlr_pointer_constraint_v1 *constraint = data;

	if (constraint->surface == server->seat->pointer_state.focused_surface) {
		set_active_constraint(server, constraint);
	}
}

/* The surface-local position of a layout point on the constrained surface (the surface origin is its xdg toplevel's scene node). */
static bool constraint_surface_coords(struct wlr_pointer_constraint_v1 *constraint, double lx, double ly, double *sx, double *sy) {
	struct wlr_xdg_surface *xdg = wlr_xdg_surface_try_from_wlr_surface(constraint->surface);
	struct wlr_scene_tree *tree = xdg != NULL ? xdg->data : NULL;
	int ox, oy;

	if (tree == NULL || !wlr_scene_node_coords(&tree->node, &ox, &oy)) {
		return false;
	}
	*sx = lx - ox;
	*sy = ly - oy;
	return true;
}

/* The pointer delta to apply to the cursor given the active constraint: locked = none; confined = the part that keeps it inside the region. */
static void constrain_delta(struct tinywl_server *server, double *dx, double *dy) {
	struct wlr_pointer_constraint_v1 *constraint = server->active_constraint;
	double sx, sy;

	if (constraint == NULL) {
		return;
	}
	if (constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
		*dx = 0;
		*dy = 0;
		return;
	}
	if (!constraint_surface_coords(constraint, server->cursor->x, server->cursor->y, &sx, &sy)) {
		return;
	}
	if (!pixman_region32_contains_point(&constraint->region, (int)floor(sx + *dx), (int)floor(sy + *dy), NULL)) {
		if (pixman_region32_contains_point(&constraint->region, (int)floor(sx + *dx), (int)floor(sy), NULL)) {
			*dy = 0;
		} else if (pixman_region32_contains_point(&constraint->region, (int)floor(sx), (int)floor(sy + *dy), NULL)) {
			*dx = 0;
		} else {
			*dx = 0;
			*dy = 0;
		}
	}
}

static void seat_pointer_focus_change(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("pointer_focus");
	struct tinywl_server *server = wl_container_of(
			listener, server, pointer_focus_change);
	/* This event is raised when the pointer focus is changed, including when the
	 * client is closed. We set the cursor image to its default if target surface
	 * is NULL */
	struct wlr_seat_pointer_focus_change_event *event = data;
	if (event->new_surface == NULL) {
#ifdef PS5WL_GUEST_WINDOW
		if (guest_cursor_owned(server))
			wlr_cursor_set_surface(server->cursor, NULL, 0, 0);
		else
#endif
			wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
	}
	constraint_follow_focus(server, event->new_surface);
}

static void seat_request_set_selection(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("seat_selection");
	/* This event is raised by the seat when a client wants to set the selection,
	 * usually when the user copies something. wlroots allows compositors to
	 * ignore such requests if they so choose, but in tinywl we always honor
	 */
	struct tinywl_server *server = wl_container_of(
			listener, server, request_set_selection);
	struct wlr_seat_request_set_selection_event *event = data;
	wlr_seat_set_selection(server->seat, event->source, event->serial);
}

static struct tinywl_toplevel *desktop_toplevel_at(
		struct tinywl_server *server, double lx, double ly,
		struct wlr_surface **surface, double *sx, double *sy) {
	/* This returns the topmost node in the scene at the given layout coords.
	 * We only care about surface nodes as we are specifically looking for a
	 * surface in the surface tree of a tinywl_toplevel. */
	struct wlr_scene_node *node = wlr_scene_node_at(
		&server->scene->tree.node, lx, ly, sx, sy);
	if (node == NULL || node->type != WLR_SCENE_NODE_BUFFER) {
		return NULL;
	}
	struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);
	struct wlr_scene_surface *scene_surface =
		wlr_scene_surface_try_from_buffer(scene_buffer);
	if (!scene_surface) {
		return NULL;
	}

	*surface = scene_surface->surface;
	/* Find the node corresponding to the tinywl_toplevel at the root of this
	 * surface tree, it is the only one for which we set the data field. */
	struct wlr_scene_tree *tree = node->parent;
	while (tree != NULL && tree->node.data == NULL) {
		tree = tree->node.parent;
	}
	return tree->node.data;
}

static void reset_cursor_mode(struct tinywl_server *server) {
	/* Reset the cursor mode to passthrough. */
	server->cursor_mode = TINYWL_CURSOR_PASSTHROUGH;
	server->grabbed_toplevel = NULL;
}

static void process_cursor_move(struct tinywl_server *server) {
	/* Move the grabbed toplevel to the new position. */
	struct tinywl_toplevel *toplevel = server->grabbed_toplevel;
	wlr_scene_node_set_position(&toplevel->scene_tree->node,
		server->cursor->x - server->grab_x,
		server->cursor->y - server->grab_y);
}

static void process_cursor_resize(struct tinywl_server *server) {
	/*
	 * Resizing the grabbed toplevel can be a little bit complicated, because we
	 * could be resizing from any corner or edge. This not only resizes the
	 * toplevel on one or two axes, but can also move the toplevel if you resize
	 * from the top or left edges (or top-left corner).
	 *
	 * Note that some shortcuts are taken here. In a more fleshed-out
	 * compositor, you'd wait for the client to prepare a buffer at the new
	 * size, then commit any movement that was prepared.
	 */
	struct tinywl_toplevel *toplevel = server->grabbed_toplevel;
	double border_x = server->cursor->x - server->grab_x;
	double border_y = server->cursor->y - server->grab_y;
	int new_left = server->grab_geobox.x;
	int new_right = server->grab_geobox.x + server->grab_geobox.width;
	int new_top = server->grab_geobox.y;
	int new_bottom = server->grab_geobox.y + server->grab_geobox.height;

	if (server->resize_edges & WLR_EDGE_TOP) {
		new_top = border_y;
		if (new_top >= new_bottom) {
			new_top = new_bottom - 1;
		}
	} else if (server->resize_edges & WLR_EDGE_BOTTOM) {
		new_bottom = border_y;
		if (new_bottom <= new_top) {
			new_bottom = new_top + 1;
		}
	}
	if (server->resize_edges & WLR_EDGE_LEFT) {
		new_left = border_x;
		if (new_left >= new_right) {
			new_left = new_right - 1;
		}
	} else if (server->resize_edges & WLR_EDGE_RIGHT) {
		new_right = border_x;
		if (new_right <= new_left) {
			new_right = new_left + 1;
		}
	}

	struct wlr_box *geo_box = &toplevel->xdg_toplevel->base->geometry;
	wlr_scene_node_set_position(&toplevel->scene_tree->node,
		new_left - geo_box->x, new_top - geo_box->y);

	int new_width = new_right - new_left;
	int new_height = new_bottom - new_top;
	wlr_xdg_toplevel_set_size(toplevel->xdg_toplevel, new_width, new_height);
}

static void process_cursor_motion(struct tinywl_server *server, uint32_t time) {
	/* If the mode is non-passthrough, delegate to those functions. */
	if (server->cursor_mode == TINYWL_CURSOR_MOVE) {
		process_cursor_move(server);
		return;
	} else if (server->cursor_mode == TINYWL_CURSOR_RESIZE) {
		process_cursor_resize(server);
		return;
	}

	/* Otherwise, find the toplevel under the pointer and send the event along. */
	double sx, sy;
	struct wlr_seat *seat = server->seat;
	struct wlr_surface *surface = NULL;
	struct tinywl_toplevel *toplevel = desktop_toplevel_at(server,
			server->cursor->x, server->cursor->y, &surface, &sx, &sy);
	if (!toplevel) {
		/* If there's no toplevel under the cursor, set the cursor image to a
		 * default. This is what makes the cursor image appear when you move it
		 * around the screen, not over any toplevels. */
		wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
	}
	if (surface) {
		/*
		 * Send pointer enter and motion events.
		 *
		 * The enter event gives the surface "pointer focus", which is distinct
		 * from keyboard focus. You get pointer focus by moving the pointer over
		 * a window.
		 *
		 * Note that wlroots will avoid sending duplicate enter/motion events if
		 * the surface has already has pointer focus or if the client is already
		 * aware of the coordinates passed.
		 */
		wlr_seat_pointer_notify_enter(seat, surface, sx, sy);
		wlr_seat_pointer_notify_motion(seat, time, sx, sy);
	} else {
		/* Clear pointer focus so future button events and such are not sent to
		 * the last client to have the cursor over it. */
		wlr_seat_pointer_clear_focus(seat);
	}
}

#ifdef PS5WL_GUEST_WINDOW
/* Native input goes to the guest's wl_pointer; only the guest's virtual
 * pointer moves the visible cursor. Neither direction echoes into the other. */
/* Routes a native delta / absolute position through the shared guest pointer
 * arithmetic (guest_pointer.c, host tested) and notifies the guest's surface. */
/* The guest window's origin in layout coordinates. It is never mapped (zero-copy presentation), so its scene tree is
 * disabled and wlr_scene_node_coords() refuses it; the guest window is fullscreen at its parent's origin. */
static void guest_window_origin(struct tinywl_toplevel *guest, int *left, int *top) {
	if (!wlr_scene_node_coords(&guest->scene_tree->node, left, top)) {
		*left = guest->scene_tree->node.x;
		*top = guest->scene_tree->node.y;
	}
}

static uint64_t monotonic_ms(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

static void guest_native_pointer_route(struct tinywl_server *server, uint32_t time,
		bool absolute, double a, double b) {
	struct tinywl_toplevel *guest = guest_core_toplevel(server);
	int left, top;
	if (guest == NULL)
		return;
	guest_window_origin(guest, &left, &top);
	struct wlr_box layout;
	wlr_output_layout_get_box(server->output_layout, NULL, &layout);
	const struct ps5wl_guest_box box = {layout.x, layout.y, layout.width, layout.height};
	double sx, sy;
	bool ok = absolute ?
		ps5wl_guest_pointer_route_absolute(&server->guest_input, a, b, &box, left, top, &sx, &sy) :
		ps5wl_guest_pointer_route_motion(&server->guest_input, a, b, server->cursor->x,
			server->cursor->y, &box, left, top, &sx, &sy);
	if (!ok)
		return;
	struct wlr_surface *surface = guest->xdg_toplevel->base->surface;
	wlr_seat_pointer_notify_enter(server->seat, surface, sx, sy);
	wlr_seat_pointer_notify_motion(server->seat, time, sx, sy);
	/* The visible cursor follows the native pointer now, not the guest's MOVE_CURSOR round trip; what the guest reports back is
	 * matched against what was shown (guest_cursor_device_motion_absolute). */
	wlr_cursor_warp(server->cursor, NULL, server->guest_input.x, server->guest_input.y);
	ps5wl_cursor_follow_sent(&server->cursor_follow, server->guest_input.x, server->guest_input.y, monotonic_ms());
}

static void guest_cursor_reenter(struct tinywl_server *server) {
	if (!guest_cursor_owned(server))
		return;
	ps5wl_cursor_follow_reset(&server->cursor_follow);
	struct wlr_box box;
	wlr_output_layout_get_box(server->output_layout, NULL, &box);
	/* The core can send its initial position before the xdg surface maps. */
	struct tinywl_toplevel *guest = guest_core_toplevel(server);
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
	struct guest_cursor_device *device;
	wl_list_for_each(device, &server->guest_cursor_devices, link) {
		if (device->have_position && wl_resource_get_client(
				guest->xdg_toplevel->base->surface->resource) == device->client) {
			wlr_cursor_warp_absolute(server->cursor, NULL, device->x, device->y);
			ps5wl_guest_pointer_set(&server->guest_input, server->cursor->x,
				server->cursor->y, box.x, box.y, box.width, box.height);
			break;
		}
	}
#endif
	if (!server->guest_input.initialized)
		ps5wl_guest_pointer_set(&server->guest_input, server->cursor->x,
			server->cursor->y, box.x, box.y, box.width, box.height);
	/* The core needs wl_pointer.enter's serial to set its ARGB cursor image.
	 * Never synthesize a motion event from its own virtual cursor position. */
	wlr_cursor_set_surface(server->cursor, NULL, 0, 0);
	int left, top;
	guest_window_origin(guest, &left, &top);
	wlr_seat_pointer_notify_enter(server->seat, guest->xdg_toplevel->base->surface,
		server->guest_input.x - left, server->guest_input.y - top);
}
#endif

/* The prompt is gone: the pointer goes back to the guest when it owns it again, else to whatever is under the cursor. */
static void server_restore_pointer(struct tinywl_server *server) {
	struct timespec t;

#ifdef PS5WL_GUEST_WINDOW
	if (guest_cursor_owned(server)) {
		guest_cursor_reenter(server);
		return;
	}
#endif
	reset_cursor_mode(server);
	clock_gettime(CLOCK_MONOTONIC, &t);
	process_cursor_motion(server, (uint32_t)((uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u));
}

static void server_cursor_motion(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("cursor_motion");
	/* This event is forwarded by the cursor when a pointer emits a _relative_
	 * pointer motion event (i.e. a delta) */
	struct tinywl_server *server =
		wl_container_of(listener, server, cursor_motion);
	struct wlr_pointer_motion_event *event = data;
	/* The cursor doesn't move unless we tell it to. The cursor automatically
	 * handles constraining the motion to the output layout, as well as any
	 * special configuration applied for the specific input device which
	 * generated the event. You can pass NULL for the device if you want to move
	 * the cursor around without any input. */
	double dx = event->delta_x, dy = event->delta_y;

	wlr_relative_pointer_manager_v1_send_relative_motion(server->relative_pointer, server->seat,
			(uint64_t)event->time_msec * 1000, dx, dy, event->unaccel_dx, event->unaccel_dy);
#ifdef PS5WL_GUEST_WINDOW
	if (guest_cursor_owned(server)) {
#if !(defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION)
		guest_native_pointer_route(server, event->time_msec, false, dx, dy);
#endif
		return;         /* PS5: the guest's mouse is the input thread's (guest_lane.h); a compositor event from before the route changed is dropped */
	}
#endif
	constrain_delta(server, &dx, &dy);
	if (dx == 0 && dy == 0 && server->active_constraint != NULL) {
		return;         /* locked, or pinned at the edge of the confinement region: the cursor and the client's motion stay where they are */
	}
	wlr_cursor_move(server->cursor, &event->pointer->base, dx, dy);
	process_cursor_motion(server, event->time_msec);
}

static void server_cursor_motion_absolute(
		struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("cursor_motion_absolute");
	/* This event is forwarded by the cursor when a pointer emits an _absolute_
	 * motion event, from 0..1 on each axis. This happens, for example, when
	 * wlroots is running under a Wayland window rather than KMS+DRM, and you
	 * move the mouse over the window. You could enter the window from any edge,
	 * so we have to warp the mouse there. There is also some hardware which
	 * emits these events. */
	struct tinywl_server *server =
		wl_container_of(listener, server, cursor_motion_absolute);
	struct wlr_pointer_motion_absolute_event *event = data;
	if (server->active_constraint != NULL && server->active_constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
		return;         /* a locked pointer does not move (absolute devices have no relative motion to report) */
	}
#ifdef PS5WL_GUEST_WINDOW
	if (guest_cursor_owned(server)) {
		guest_native_pointer_route(server, event->time_msec, true, event->x, event->y);
		return;
	}
#endif
	wlr_cursor_warp_absolute(server->cursor, &event->pointer->base, event->x,
		event->y);
	process_cursor_motion(server, event->time_msec);
}

static void server_cursor_button(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("cursor_button");
	/* This event is forwarded by the cursor when a pointer emits a button
	 * event. */
	struct tinywl_server *server =
		wl_container_of(listener, server, cursor_button);
	struct wlr_pointer_button_event *event = data;
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION && defined(PS5WL_GUEST_WINDOW)
	if (guest_cursor_owned(server))
		return;         /* the guest's mouse is the input thread's (guest_lane.h); a compositor event from before the route changed is dropped */
#endif
	/* Notify the client with pointer focus that a button press has occurred */
	wlr_seat_pointer_notify_button(server->seat,
			event->time_msec, event->button, event->state);
	if (event->state == WL_POINTER_BUTTON_STATE_RELEASED) {
		/* If you released any buttons, we exit interactive move/resize mode. */
		reset_cursor_mode(server);
	} else {
		/* Focus that client if the button was _pressed_ */
		double sx, sy;
		struct wlr_surface *surface = NULL;
		struct tinywl_toplevel *toplevel = desktop_toplevel_at(server,
				server->cursor->x, server->cursor->y, &surface, &sx, &sy);
		focus_toplevel(toplevel);
	}
}

static void server_cursor_axis(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("cursor_axis");
	/* This event is forwarded by the cursor when a pointer emits an axis event,
	 * for example when you move the scroll wheel. */
	struct tinywl_server *server =
		wl_container_of(listener, server, cursor_axis);
	struct wlr_pointer_axis_event *event = data;
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION && defined(PS5WL_GUEST_WINDOW)
	if (guest_cursor_owned(server))
		return;         /* ditto */
#endif
	/* Notify the client with pointer focus of the axis event. */
	wlr_seat_pointer_notify_axis(server->seat,
			event->time_msec, event->orientation, event->delta,
			event->delta_discrete, event->source, event->relative_direction);
}

static void server_cursor_frame(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("cursor_frame");
	/* This event is forwarded by the cursor when a pointer emits an frame
	 * event. Frame events are sent after regular pointer events to group
	 * multiple events together. For instance, two axis events may happen at the
	 * same time, in which case a frame event won't be sent in between. */
	struct tinywl_server *server =
		wl_container_of(listener, server, cursor_frame);
	/* Notify the client with pointer focus of the frame event. */
	wlr_seat_pointer_notify_frame(server->seat);
}

#ifdef PS5WL_PS5
/* The render of a commit completed and the backend submitted its flip (backend.c render_ready, dispatch thread): the guest's
 * images that commit composed are free (`done`), then the frame callbacks go out. Before the render wait moved to a worker
 * thread both happened inside output_frame; the order is unchanged, the dispatch thread just no longer sleeps in between. */
#if PS5WL_PF
uint64_t (*pcomp_pf_gpu_clock)(uint64_t ticks);
static void (*pcomp_radv_tag)(uint64_t commit_seq);

static void pcomp_submit_begin(uint32_t commit_seq, uint64_t stamp[2]) {
	stamp[0] = pcomp_pf_start();
	if (stamp[0]) {
		if (pcomp_radv_tag) pcomp_radv_tag(commit_seq);
		stamp[1] = pcomp_pf_cpu();
	}
}

static void pcomp_submit_end(uint32_t commit_seq, uint64_t point, const uint64_t stamp[2]) {
	if (!stamp[0]) return;
	const uint64_t end = ps5pf_now_ns();
	const uint64_t cpu = pcomp_pf_cpu_elapsed(stamp[1]);
	if (pcomp_radv_tag) pcomp_radv_tag(0);
	ps5pf_rec(COMP_NATIVE_SUBMIT, pcomp_pf_tid(), stamp[0], end, commit_seq, point, cpu);
}

#if defined(PS5WL_SESSION) && PS5WL_SESSION && defined(LKL_LOG_READ_PF)
extern int ps5wl_core_ctl(unsigned op, void *args);

/* Window-boundary heartbeat (common/ps5log/pf.c): the pf worker calls this every millisecond from 100 ms before a window to 150 ms after it.  It reads
 * the core's PF ring with a cursor of its own (LOG_READ is stateless, so it does not disturb the 50 ms follower in session_ps5.c) and forwards only
 * the core's `pf core hb` lines to the relay at once.  This is the only forwarder of those lines: the follower skips them once the hook below is installed. */
static void pcomp_hb_poll(void) {
	static lkl_u64 cursor = UINT64_MAX; /* clamped to the ring head by the first read */
	static char carry[512];
	static size_t carried;
	if (!ps5wl_session_log_ready()) return;
	for (unsigned batch = 0; batch < 4; batch++) {
		char buf[4096];
		struct lkl_ctl_log_read_args a = {
			.size = sizeof(a), .buf = buf, .buf_len = sizeof(buf),
			.cursor = cursor, .flags = LKL_LOG_READ_PF,
		};
		if (ps5wl_core_ctl(LKL_CTL_LOG_READ, &a) || a.out_len > sizeof(buf)) return;
		cursor = a.cursor;
		if (a.out_lost_bytes) carried = 0;
		for (unsigned i = 0; i < a.out_len; i++) {
			if (buf[i] != '\n') {
				if (carried < sizeof(carry) - 1) carry[carried++] = buf[i];
				continue;
			}
			carry[carried] = '\0';
			if (carried > 11 && !memcmp(carry, "pf core hb ", 11)) ps5log("%s", carry);
			carried = 0;
		}
		if (a.out_len < sizeof(buf) - 511) break;
	}
}

/* Last-gasp source `core` (common/ps5log/gasp.c), every 5 ms on a thread of its own: reads the core's PF ring with a cursor of its own, like pcomp_hb_poll, and
 * sends the core's `pf core hb`, `pf core vit`, `pf core crash`, `pf core mt` and `pf core gc` lines (the between-windows heartbeat, the cumulative vital signs of core/target/ps5/ps5_vitals.c, the
 * panic/trap/double-fault report of the heartbeat thread's crash detector, the memory-type change steps of core/target/ps5/ps5_hwdiag.c, and the GPU state line of core/target/ps5_diag/ps5_gpuhang.c:
 * CP/GRBM/GCVM registers, the gc driver's reset/page-fault counters and gfx ring owner) as UDP datagrams the moment they are read.  Nothing here touches the relay ring or the TCP stream. */
static void pcomp_gasp_core(void *ctx) {
	(void)ctx;
	static lkl_u64 cursor = UINT64_MAX; /* clamped to the ring head by the first read */
	static char carry[PS5GASP_LINE_MAX - 64]; /* the vitals line is ~800 bytes; a longer line is cut, never split */
	static size_t carried;
	if (!ps5wl_session_log_ready()) return;
	for (unsigned batch = 0; batch < 4; batch++) {
		char buf[4096];
		struct lkl_ctl_log_read_args a = {
			.size = sizeof(a), .buf = buf, .buf_len = sizeof(buf),
			.cursor = cursor, .flags = LKL_LOG_READ_PF,
		};
		if (ps5wl_core_ctl(LKL_CTL_LOG_READ, &a) || a.out_len > sizeof(buf)) return;
		cursor = a.cursor;
		if (a.out_lost_bytes) carried = 0;
		for (unsigned i = 0; i < a.out_len; i++) {
			if (buf[i] != '\n') {
				if (carried < sizeof(carry) - 1) carry[carried++] = buf[i];
				continue;
			}
			carry[carried] = '\0';
			if (carried > 11 && (!memcmp(carry, "pf core hb ", 11) || !memcmp(carry, "pf core vit ", 12) || !memcmp(carry, "pf core crash ", 14) || !memcmp(carry, "pf core mt ", 11) || !memcmp(carry, "pf core gc ", 11)))
				ps5gasp_send("core", "%s", carry);
			carried = 0;
		}
		if (a.out_len < sizeof(buf) - 511) break;
	}
}
#endif

static void pcomp_radv_init(void) {
	void (*set_default_sink)(ps5pf_rec_fn) =
		(void (*)(ps5pf_rec_fn))ps5wl_vulkan_symbol("ps5wl_radv_pf_set_sink");
	if (set_default_sink) set_default_sink(ps5pf_rec);
	void (*set_sink)(ps5pf_rec_fn) =
		(void (*)(ps5pf_rec_fn))ps5wl_vulkan_symbol("ps5wl_radv_pf_set_comp_sink");
	if (set_sink) set_sink(ps5pf_rec_comp);
	pcomp_radv_tag = (void (*)(uint64_t))ps5wl_vulkan_symbol("ps5wl_radv_pf_set_tag");
	pcomp_pf_gpu_clock = (uint64_t (*)(uint64_t))
		ps5wl_vulkan_symbol("ps5wl_radv_pf_gpu_to_mono_ns");
#if defined(PS5WL_SESSION) && PS5WL_SESSION && defined(LKL_LOG_READ_PF)
	ps5pf_set_hb_poll(pcomp_hb_poll);
	ps5wl_session_core_hb_direct();
	/* 5 ms, not 20: 21 of 38 console deaths in collect-pf46/pf95b fell within -110..+145 ms of a pf window open, so the last hb line has to be at most one tick old (docs/PS5_FIRST_CORE_RUN.md "Death census 2"). */
	if (ps5pf_enabled("gasp")) ps5gasp_add_source("core", 5, pcomp_gasp_core, NULL);
#endif
}

#ifdef PS5WL_GUEST_WINDOW
/* SHM carries no img_seq: join to the core present by its surface and
 * wl_surface.frame callback object IDs, as sent on the wire. */
static struct tinywl_server *pcomp_shm_server;

static uint64_t pcomp_shm_begin(struct wlr_surface *surface) {
	const uint64_t t = pcomp_pf_start();
	if (!t || pcomp_shm_server->session == NULL) return 0;
	struct wlr_xdg_toplevel *toplevel = wlr_xdg_toplevel_try_from_wlr_surface(surface);
	return toplevel && toplevel->app_id && pcomp_shm_server->core_app_id &&
		strcmp(toplevel->app_id, pcomp_shm_server->core_app_id) == 0 ? t : 0;
}

static void pcomp_shm_recv(struct wlr_surface *surface, const struct wlr_surface_state *state,
		struct wl_resource *buffer, uint64_t t) {
	const uint64_t key = wlr_shm_pf_buffer_key(buffer);
	const uint32_t callback = wlr_surface_pf_callback(state);
	if (!key || !callback) return;
	const uint32_t id = wl_resource_get_id(surface->resource);
	ps5pf_rec(COMP_SHM_RECV, pcomp_pf_tid(), t, t, id, callback, state->seq);
	ps5pf_rec(COMP_SHM_BUFFER, pcomp_pf_tid(), t, t, id, callback, key);
}

static void pcomp_shm_upload(struct wlr_surface *surface, uint32_t callback,
		uint32_t seq, uint64_t t) {
	PCOMP_END(COMP_SHM_UPLOAD, t, wl_resource_get_id(surface->resource), callback, seq);
}

static void pcomp_shm_done(struct wlr_surface *surface, uint32_t callback) {
	const uint64_t t = pcomp_shm_begin(surface);
	PCOMP_AT(COMP_SHM_DONE, t, wl_resource_get_id(surface->resource), callback, 0);
}

static uint64_t pcomp_shm_map_begin(struct wl_client *client) {
	const uint64_t t = pcomp_pf_start();
	if (!t || pcomp_shm_server->session == NULL) return 0;
	struct tinywl_toplevel *guest = guest_core_toplevel(pcomp_shm_server);
	return guest && wl_resource_get_client(guest->xdg_toplevel->base->surface->resource) == client ? t : 0;
}

static void pcomp_shm_map_end(uint64_t t, uint32_t pool, uint32_t bytes, bool ok) {
	PCOMP_END(COMP_SHM_MAP, t, pool, bytes, ok);
}

static void pcomp_shm_init(struct tinywl_server *server) {
	static const struct wlr_surface_pf_hooks hooks = {
		.begin = pcomp_shm_begin, .recv = pcomp_shm_recv,
		.upload = pcomp_shm_upload, .done = pcomp_shm_done,
	};
	pcomp_shm_server = server;
	wlr_surface_pf_set_hooks(&hooks);
	wlr_shm_pf_set_hooks(pcomp_shm_map_begin, pcomp_shm_map_end);
}

static void pcomp_shm_bind(struct tinywl_server *server, uint32_t commit_seq) {
	const uint64_t t = pcomp_pf_start();
	if (!t || server->session == NULL) return;
	struct tinywl_toplevel *guest = guest_core_toplevel(server);
	if (!guest || !guest->scene_tree->node.enabled) return;
	struct wlr_surface *surface = guest->xdg_toplevel->base->surface;
	const struct wlr_surface_state *state = &surface->current;
	if (!wlr_surface_state_has_buffer(state)) return;
	/* wlroots prepends applied callbacks: the head belongs to the latest
	 * core frame, while older pending callbacks can still get done. */
	const uint32_t callback = wlr_surface_pf_callback(state);
	if (callback)
		ps5pf_rec(COMP_SHM_BIND, pcomp_pf_tid(), t, t,
			commit_seq, wl_resource_get_id(surface->resource), callback);
}
#endif
#endif

static void server_render_done(void *data, uint32_t commit_seq) {
	struct tinywl_server *server = data;
	if (server->zc_scanout != NULL)
		ps5_zc_scanout_render_complete(server->zc_scanout, commit_seq);
	struct tinywl_output *output;
	wl_list_for_each(output, &server->outputs, link) {
		if (!output->frame_done_deferred)
			continue;
		output->frame_done_deferred = false;
		struct wlr_scene_output *scene_output = wlr_scene_get_scene_output(server->scene, output->wlr_output);
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		ps5_guest_clock_from_host_timespec(&now);
		if (scene_output != NULL)
			wlr_scene_output_send_frame_done(scene_output, &now);
		PDISP_FRAME_CALLBACKS(commit_seq);
		PCOMP_EVENT(COMP_CALLBACKS, commit_seq, 0, 0);
	}
}
#endif

/* ---- Renderer loss -------------------------------------------------------------------------------------------------------------------
 * wlroots' Vulkan renderer emits renderer->events.lost when a queue submit answered VK_ERROR_DEVICE_LOST (render/vulkan/pass.c); nothing listened. On the console the failed frame
 * ended the process ("STOP Vulkan scene build failed", exit 2) and the Linux guest with it. A Linux compositor survives a GPU reset the way sway and kwin do on a robustness reset:
 * it makes a new renderer and a new allocator, hands them to the compositor global and to every output, and carries on. Clients' surfaces get new textures from their next commit,
 * the scene's own buffers (the guest's scanout images, the cursor) are imported again by the new renderer when it draws them. The guest is not touched: its GPU contexts that were
 * lost have their own error (gpud), the session stays.
 * Runs from a timer, never inside the render pass that reported the loss. At most RENDERER_RECOVER_MAX losses per RENDERER_RECOVER_WINDOW_MS: a device that is lost again at once
 * is an unrecoverable loss (server_gpu_dead).
 * Console: the process's RADV queue is shared by every device in it and its loss is for good (ps5wl_radv_gpu_retire_state() == -1): a new device would be lost on its first submit,
 * so then nothing is attempted and the guest is shut down (server_gpu_dead). The old renderer is never destroyed (its imports of VideoOut buffers and guest memory may still be
 * read by the lost device's work); the textures that refer to it are detached through its destroy signal. */
#define RENDERER_RECOVER_MAX 3
#define RENDERER_RECOVER_WINDOW_MS 60000
#define RENDERER_RECOVER_SETTLE_MS 4000
/* After a loss that cannot be recovered, or a quit while the queue is lost: the guest gets its own power-button policy for this long, then Force off (HALT) for this long, then the process ends
 * as it always did. */
#define GPU_DEAD_SHUTDOWN_MS 30000
#define GPU_DEAD_FORCE_MS 30000
/* While a quit is in progress the queue is checked this often. */
#define GPU_DEAD_WATCH_MS 1000

static uint64_t server_now_ms(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

/* Whether the process's GPU queue is lost right now. Console: the RADV winsys says so (ps5wl_radv_queue_lost, Mesa 0142; an older winsys only has ps5wl_radv_gpu_retire_state() == -1, which stays -1
 * for good). Host: only the tests' switch. */
static bool server_gpu_queue_lost(void) {
#ifdef PS5WL_PS5
	static int (*lost)(void), (*state)(void);
	static bool looked;
	if (!looked) {
		lost = (int (*)(void))dlsym(RTLD_DEFAULT, "ps5wl_radv_queue_lost");
		state = (int (*)(void))dlsym(RTLD_DEFAULT, "ps5wl_radv_gpu_retire_state");
		looked = true;
	}
	if (lost != NULL)
		return lost() != 0;
	return state != NULL && state() < 0;
#else
	return getenv("PS5WL_TEST_QUEUE_LOST") != NULL;
#endif
}

/* Asks the winsys to make a lost queue usable again (Mesa 0142: a new ring and marker, the devices with unfinished work lost, a probe that proves the GPU takes work). It can take seconds
 * (the feeder is given 5 s, the probe 1 s). True when the queue is usable. An older winsys has no such call: a lost queue stays lost. Host: the tests' switch. */
static bool server_gpu_queue_recover(void) {
#ifdef PS5WL_PS5
	static int (*recover)(void);
	static bool looked;
	if (!looked) {
		recover = (int (*)(void))dlsym(RTLD_DEFAULT, "ps5wl_radv_queue_recover");
		looked = true;
	}
	return recover != NULL && recover() != 0;
#else
	return getenv("PS5WL_TEST_QUEUE_RECOVER") != NULL;
#endif
}

/* The stage lengths. Host tests shorten them (PS5WL_TEST_GPU_DEAD_MS: both). */
static uint64_t server_gpu_dead_stage_ms(uint64_t ms) {
#ifndef PS5WL_PS5
	const char *test = getenv("PS5WL_TEST_GPU_DEAD_MS");
	if (test != NULL)
		return (uint64_t)strtoull(test, NULL, 10);
#endif
	return ms;
}

/* Nothing renders from here on: the GPU cannot be used again in this process. The clock of the bounded exit (Force off after GPU_DEAD_SHUTDOWN_MS, the
 * last resort GPU_DEAD_FORCE_MS later) runs on the session thread (session_thread.c), so it still runs when this thread is the one stuck in the GPU. */
static bool server_gpu_is_dead(const struct tinywl_server *server) {
	return server->st != NULL && ps5wl_st_gpu_is_dead(server->st);
}

static void server_gpu_dead_begin(struct tinywl_server *server, const char *why) {
	if (server_gpu_is_dead(server))
		return;
#ifdef PS5WL_PS5
	ps5log("GPU lost for good (%s): shutting the guest down; no more rendering", why);
#else
	wlr_log(WLR_ERROR, "GPU lost for good (%s): shutting the guest down; no more rendering", why);
#endif
	if (server->st != NULL)
		ps5wl_st_gpu_dead(server->st);
}

/* The GPU cannot be used again in this process (the queue is lost for good, or no new renderer could be made, or it was lost again and again). Nothing renders from here on. The Linux guest is
 * not killed: it gets its power button (server_quit, as the Quit prompt does) so it syncs its disks and stops its services; when it ends, the session thread leaves the compositor through the normal
 * teardown, which keeps the GPU mappings when the drain is refused. If it does not stop, Force off after GPU_DEAD_SHUTDOWN_MS and the old exit after GPU_DEAD_FORCE_MS more. */
static void server_gpu_dead(struct tinywl_server *server, const char *why) {
	if (server_gpu_is_dead(server))
		return;
	server_gpu_dead_begin(server, why);
	server_quit(server, false);
}

static void server_renderer_unrecoverable(struct tinywl_server *server, const char *why) {
	server->renderer_recovering = false;
	server_gpu_dead(server, why);
}

static void server_renderer_lost(struct wl_listener *listener, void *data) {
	struct tinywl_server *server = wl_container_of(listener, server, renderer_lost);
	(void)data;
	if (server->renderer_recovering || server_gpu_is_dead(server))
		return;
	/* Whether the queue is lost for good is decided from the timer (server_recover_renderer asks the winsys to recover it): never here, inside the render pass. */
#ifdef PS5WL_PS5
	ps5log("renderer lost: VK_ERROR_DEVICE_LOST; replacing the renderer");
#else
	wlr_log(WLR_ERROR, "renderer lost: VK_ERROR_DEVICE_LOST; replacing the renderer");
#endif
	server->renderer_recovering = true;
	server->renderer_recover_since_ms = server_now_ms();
	wl_event_source_timer_update(server->renderer_recover_timer, 1);
}

/* A new renderer and allocator for the compositor, outputs and (console) backend and zero-copy scanout; the old pair goes. False when it could not be done. */
static bool server_renderer_replace(struct tinywl_server *server) {
	bool gpu = false;
#ifdef PS5WL_PS5
	struct wlr_renderer *renderer = ps5_renderer_create(&gpu);
	if (renderer != NULL && !gpu) {
		wlr_renderer_destroy(renderer);   /* the session needs Vulkan: a CPU renderer is no replacement */
		return false;
	}
#else
	struct wlr_renderer *renderer = wlr_renderer_autocreate(server->backend);
	(void)gpu;
#endif
	if (renderer == NULL)
		return false;
#ifdef PS5WL_PS5
	struct wlr_allocator *allocator = ps5_allocator_create(server->backend);
#else
	struct wlr_allocator *allocator = wlr_allocator_autocreate(server->backend, renderer);
#endif
	if (allocator == NULL) {
		wlr_renderer_destroy(renderer);
		return false;
	}
	struct tinywl_output *output;
	wl_list_for_each(output, &server->outputs, link) {
		if (!wlr_output_init_render(output->wlr_output, allocator, renderer))
			return false;   /* outputs already switched point at the new pair: the caller ends the process, nothing is destroyed */
	}
	struct wlr_renderer *old = server->renderer;
	struct wlr_allocator *old_allocator = server->allocator;
	wl_list_remove(&server->renderer_lost.link);
	wlr_compositor_set_renderer(server->compositor, renderer);   /* before the old one's destroy signal: it would clear it */
#ifdef PS5WL_PS5
	ps5_backend_set_render(server->backend, renderer, server_render_done, server);
	if (server->zc_scanout != NULL)
		ps5_zc_scanout_set_renderer(server->zc_scanout, renderer, true);   /* the lost renderer is kept: so are its textures */
#if PS5WL_PF
	wlr_vk_renderer_pf_init(renderer, pcomp_submit_begin, pcomp_submit_end);
#endif
#endif
	server->renderer = renderer;
	server->allocator = allocator;
	server->renderer_lost.notify = server_renderer_lost;
	wl_signal_add(&renderer->events.lost, &server->renderer_lost);
	wlr_allocator_destroy(old_allocator);
	/* Console: detach, do not destroy. Scene buffers, client buffers and the cursor drop their textures of the old renderer when it announces its destruction; the device and its imports
	 * stay until the process ends. Host: the renderer is destroyed, unless PS5WL_KEEP_LOST_RENDERER is set (the test of the console's way). */
#ifdef PS5WL_PS5
	const bool keep = true;
#else
	const bool keep = getenv("PS5WL_KEEP_LOST_RENDERER") != NULL;
#endif
	if (keep) {
		wl_signal_emit_mutable(&old->events.destroy, old);
#ifdef PS5WL_PS5
		ps5log("renderer replaced; the lost renderer's device and imports are kept until the process ends");
#else
		wlr_log(WLR_INFO, "renderer replaced (the lost one is kept)");
#endif
	} else {
		wlr_renderer_destroy(old);
#ifdef PS5WL_PS5
		ps5log("renderer replaced");
#else
		wlr_log(WLR_INFO, "renderer replaced");
#endif
	}
	wl_list_for_each(output, &server->outputs, link) {
		struct wlr_scene_output *scene_output = wlr_scene_get_scene_output(server->scene, output->wlr_output);
		if (scene_output != NULL)
			wlr_damage_ring_add_whole(&scene_output->damage_ring);
		wlr_output_schedule_frame(output->wlr_output);
	}
	return true;
}

static int server_recover_renderer(void *data) {
	struct tinywl_server *server = data;
	const uint64_t now = server_now_ms();
#ifdef PS5WL_PS5
	/* A render in flight on the lost device is reported (failed, after its bounded wait) before the backend is given another renderer. */
	if (ps5_backend_render_done_pending(server->backend) && now - server->renderer_recover_since_ms < RENDERER_RECOVER_SETTLE_MS) {
		wl_event_source_timer_update(server->renderer_recover_timer, 20);
		return 0;
	}
#endif
	/* The queue first: a lost queue would lose the new device on its first submit. The winsys recovers it (new ring, the devices that had unfinished work lost) or it stays lost for good. */
	if (server_gpu_queue_lost()) {
#ifdef PS5WL_PS5
		ps5log("renderer lost and the process's GPU queue with it: asking the winsys to recover it");
#else
		wlr_log(WLR_ERROR, "renderer lost and the process's GPU queue with it: asking the winsys to recover it");
#endif
		if (!server_gpu_queue_recover()) {
			server_renderer_unrecoverable(server, "the process's GPU queue is lost and could not be recovered; no new device can submit");
			return 0;
		}
	}
	const unsigned budget = sizeof(server->renderer_recoveries) / sizeof(server->renderer_recoveries[0]);
	unsigned recent = 0;
	for (unsigned i = 0; i < budget; i++)
		if (server->renderer_recoveries[i] != 0 && now - server->renderer_recoveries[i] < RENDERER_RECOVER_WINDOW_MS)
			recent++;
	if (recent >= RENDERER_RECOVER_MAX) {
		server_renderer_unrecoverable(server, "the renderer was lost again and again");
		return 0;
	}
	if (!server_renderer_replace(server)) {
		server_renderer_unrecoverable(server, "no new renderer could be made");
		return 0;
	}
	/* oldest slot first */
	unsigned oldest = 0;
	for (unsigned i = 1; i < budget; i++)
		if (server->renderer_recoveries[i] < server->renderer_recoveries[oldest])
			oldest = i;
	server->renderer_recoveries[oldest] = now;
	server->renderer_recovered++;
	server->renderer_recovering = false;
	return 0;
}

static void output_frame(struct wl_listener *listener, void *data) {
#ifdef PS5WL_PS5
	struct ps5_safety_marker marker = ps5_safety_marker_enter("output_frame");
	PDISP_OUTPUT_FRAME_BEGIN();
#if PS5WL_PF
	const struct pcomp_frame_event frame_event = pcomp_frame_event.t ? pcomp_frame_event :
		(struct pcomp_frame_event){pcomp_pf_start(), 1};
#endif
#endif
	/* This function is called every time an output is ready to display a frame,
	 * generally at the output's refresh rate (e.g. 60Hz). */
	struct tinywl_output *output = wl_container_of(listener, output, frame);
	struct wlr_scene *scene = output->server->scene;
#ifdef PS5WL_PS5
	/* A flip or idle frame can dispatch before the sampled input's fd. */
	ps5_backend_dispatch_input(output->server->backend);
#endif

	struct wlr_scene_output *scene_output = wlr_scene_get_scene_output(
		scene, output->wlr_output);

	/* Render the scene if needed and commit the output */
#if defined(PS5WL_PS5) && PS5WL_TEST_SECONDS > 0
	struct timespec cpu_begin, cpu_end;
	bool cpu_clock_valid = clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_begin) == 0;
#endif
#ifdef PS5WL_PS5
	/* Same build/commit sequence as wlr_scene_output_commit, but retain the
	 * failing phase for bounded console diagnostics. */
	bool built = true, committed = true;
#if PS5WL_PF
	const uint32_t commit_seq = output->wlr_output->commit_seq + 1;
#endif
	if (!output->server->renderer_recovering && !server_gpu_is_dead(output->server) && wlr_scene_output_needs_frame(scene_output)) {
		struct wlr_output_state state;
		wlr_output_state_init(&state);
#if PS5WL_PF
		PCOMP_AT(COMP_FRAME_EVENT, frame_event.t, commit_seq, frame_event.reason, 0);
		PCOMP_START(pf_build);
		const bool vk = pf_build && wlr_renderer_is_vk(output->server->renderer);
		if (vk) wlr_vk_renderer_pf_frame(output->server->renderer, commit_seq);
		const uint64_t cpu_start = (pf_build || PS5WL_DISPLAY_PIPE) ? pcomp_pf_cpu() : 0;
#if PS5WL_DISPLAY_PIPE
		pdisp_render_start_at(pf_build ? pf_build : pdisp_now(),
			cpu_start == UINT64_MAX ? 0 : cpu_start);
#endif
#else
		PDISP_RENDER_START();
#endif
		/* The 213 s and 1064 s stalls named only "output_frame": the watchdog now names which stretch of it is stuck. */
		struct ps5_safety_marker build_marker = ps5_safety_marker_enter("output_frame:scene_build");
		built = wlr_scene_output_build_state(scene_output, &state, NULL);
		ps5_safety_marker_leave(build_marker);
#if PS5WL_PF
		if (pf_build || PS5WL_DISPLAY_PIPE) {
			const uint64_t end = ps5pf_now_ns();
			const uint64_t cpu_end = pcomp_pf_cpu();
#if PS5WL_DISPLAY_PIPE
			pdisp_render_end_at(end ? end : pdisp_now(),
				cpu_end == UINT64_MAX ? 0 : cpu_end);
#endif
			if (vk) wlr_vk_renderer_pf_frame(output->server->renderer, 0);
			if (pf_build) {
				const uint64_t cpu = cpu_start <= cpu_end && cpu_end != UINT64_MAX ?
					cpu_end - cpu_start : UINT64_MAX;
				ps5pf_rec(COMP_SCENE_BUILD, pcomp_pf_tid(), pf_build, end, commit_seq, cpu, built);
			}
		}
#else
		PDISP_RENDER_END();
#endif
		struct ps5_safety_marker commit_marker = ps5_safety_marker_enter("output_frame:output_commit");
		committed = built && wlr_output_commit_state(output->wlr_output, &state);
		ps5_safety_marker_leave(commit_marker);
#if PS5WL_PF && defined(PS5WL_GUEST_WINDOW)
		if (committed && (state.committed & WLR_OUTPUT_STATE_BUFFER))
			pcomp_shm_bind(output->server, commit_seq);
#endif
		wlr_output_state_finish(&state);
	}
#if PS5WL_PF
	else PCOMP_AT(COMP_FRAME_EVENT, frame_event.t, 0, frame_event.reason, 0);
#endif
	/* A lost renderer being replaced (server_renderer_lost) is not a failed frame: the next renderer draws it. Any other failed frame means the GPU cannot be trusted any more: the guest is shut
	 * down through its power button (server_gpu_dead), where it used to be killed with the process (STOP ..., exit 2). */
	if (!committed && !output->server->renderer_recovering && !server_gpu_is_dead(output->server) && wlr_renderer_is_vk(output->server->renderer))
		server_gpu_dead(output->server, built ? "Vulkan output commit failed" : "Vulkan scene build failed");
#else
	if (!output->server->renderer_recovering && !server_gpu_is_dead(output->server))
		wlr_scene_output_commit(scene_output, NULL);
#endif
#if defined(PS5WL_PS5) && PS5WL_TEST_SECONDS > 0
	cpu_clock_valid &= clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_end) == 0;
	static uint64_t cpu_ns, frames;
	static bool clock_failure_logged;
	if (cpu_clock_valid) {
		cpu_ns += (cpu_end.tv_sec - cpu_begin.tv_sec) * UINT64_C(1000000000) +
			cpu_end.tv_nsec - cpu_begin.tv_nsec;
		if (++frames % (60 * 15) == 0) ps5log("composition_cpu frames=%llu ns_per_frame=%llu",
			(unsigned long long)frames, (unsigned long long)(cpu_ns / frames));
	} else if (!clock_failure_logged) {
		clock_failure_logged = true;
		ps5log("composition_cpu unavailable clock_gettime errno=%d", errno);
	}
#endif

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
#ifdef PS5WL_PS5
	ps5_guest_clock_from_host_timespec(&now);
#endif
#ifdef PS5WL_PS5
	if (ps5_backend_render_done_pending(output->server->backend))
		output->frame_done_deferred = true; /* server_render_done sends them once the render completed */
	else
#endif
	wlr_scene_output_send_frame_done(scene_output, &now);
#ifdef PS5WL_PS5
	PDISP_OUTPUT_FRAME_END();
	ps5_safety_marker_leave(marker);
#endif
}

static void output_request_state(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("output_request_state");
	/* This function is called when the backend requests a new state for
	 * the output. For example, Wayland and X11 backends request a new mode
	 * when the output window is resized. */
	struct tinywl_output *output = wl_container_of(listener, output, request_state);
	const struct wlr_output_event_request_state *event = data;
	wlr_output_commit_state(output->wlr_output, event->state);
}

static void output_destroy(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("output_destroy");
	struct tinywl_output *output = wl_container_of(listener, output, destroy);

	wl_list_remove(&output->frame.link);
	wl_list_remove(&output->request_state.link);
	wl_list_remove(&output->destroy.link);
	wl_list_remove(&output->link);
	free(output);
}

static void server_new_output(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("new_output");
	/* This event is raised by the backend when a new output (aka a display or
	 * monitor) becomes available. */
	struct tinywl_server *server =
		wl_container_of(listener, server, new_output);
	struct wlr_output *wlr_output = data;

	/* Configures the output created by the backend to use our allocator
	 * and our renderer. Must be done once, before committing the output */
	wlr_output_init_render(wlr_output, server->allocator, server->renderer);

	/* The output may be disabled, switch it on. */
	struct wlr_output_state state;
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, true);
#ifdef PS5WL_PS5
	/* VideoOut's registered format scans out R,G,B,X bytes: request XBGR
	 * rather than wlroots' XRGB default (B,G,R,X bytes) for both RADV
	 * host-memory render targets and the pixman fallback. */
	wlr_output_state_set_render_format(&state, DRM_FORMAT_XBGR8888);
#endif

	/* Some backends don't have modes. DRM+KMS does, and we need to set a mode
	 * before we can use the output. The mode is a tuple of (width, height,
	 * refresh rate), and each monitor supports only a specific set of modes. We
	 * just pick the monitor's preferred mode, a more sophisticated compositor
	 * would let the user configure it. */
	struct wlr_output_mode *mode = wlr_output_preferred_mode(wlr_output);
	if (mode != NULL) {
		wlr_output_state_set_mode(&state, mode);
	}

	/* Atomically applies the new output state. */
	wlr_output_commit_state(wlr_output, &state);
#ifdef PS5WL_PS5
	ps5log("initial output commit returned");
#endif
	wlr_output_state_finish(&state);

	/* Allocates and configures our state for this output */
	struct tinywl_output *output = calloc(1, sizeof(*output));
	output->wlr_output = wlr_output;
	output->server = server;

	/* Sets up a listener for the frame event. */
	output->frame.notify = output_frame;
	wl_signal_add(&wlr_output->events.frame, &output->frame);

	/* Sets up a listener for the state request event. */
	output->request_state.notify = output_request_state;
	wl_signal_add(&wlr_output->events.request_state, &output->request_state);

	/* Sets up a listener for the destroy event. */
	output->destroy.notify = output_destroy;
	wl_signal_add(&wlr_output->events.destroy, &output->destroy);

	wl_list_insert(&server->outputs, &output->link);

	/* Adds this to the output layout. The add_auto function arranges outputs
	 * from left-to-right in the order they appear. A more sophisticated
	 * compositor would let the user configure the arrangement of outputs in the
	 * layout.
	 *
	 * The output layout utility automatically adds a wl_output global to the
	 * display, which Wayland clients can see to find out information about the
	 * output (such as DPI, scale factor, manufacturer, etc).
	 */
#ifdef PS5WL_PS5
	ps5log("creating output layout global and scene output");
#endif
	struct wlr_output_layout_output *l_output = wlr_output_layout_add_auto(server->output_layout,
		wlr_output);
	struct wlr_scene_output *scene_output = wlr_scene_output_create(server->scene, wlr_output);
#ifdef PS5WL_PS5
	ps5log("output layout=%p scene_output=%p", (void *)l_output, (void *)scene_output);
#endif
	wlr_scene_output_layout_add_output(server->scene_layout, l_output, scene_output);
}

static void apply_xdg_toplevel_fullscreen(struct tinywl_toplevel *toplevel);

static void toplevel_list_add(struct tinywl_toplevel *toplevel) {
	if (!toplevel->listed) {
		wl_list_insert(&toplevel->server->toplevels, &toplevel->link);
		toplevel->listed = true;
		server_publish_input_route(toplevel->server);
	}
}

static void toplevel_list_del(struct tinywl_toplevel *toplevel) {
	if (toplevel->listed) {
		wl_list_remove(&toplevel->link);
		toplevel->listed = false;
		server_publish_input_route(toplevel->server);
	}
}

static void xdg_toplevel_map(struct wl_listener *listener, void *data) {
#ifdef PS5WL_PS5
	struct ps5_safety_marker marker = ps5_safety_marker_enter("xdg_toplevel_map");
#endif
	/* Called when the surface is mapped, or ready to display on-screen. */
	struct tinywl_toplevel *toplevel = wl_container_of(listener, toplevel, map);

	toplevel_list_add(toplevel);
#ifdef PS5WL_GUEST_WINDOW
	if (toplevel->server->session != NULL && is_core_toplevel(toplevel))
		apply_xdg_toplevel_fullscreen(toplevel);
#endif
	focus_toplevel(toplevel);
#ifdef PS5WL_GUEST_WINDOW
	if (is_core_toplevel(toplevel))
		guest_cursor_reenter(toplevel->server);
#endif
#ifdef PS5WL_PS5
	ps5_safety_marker_leave(marker);
#endif
}

static void xdg_toplevel_unmap(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("xdg_toplevel_unmap");
	/* Called when the surface is unmapped, and should no longer be shown. */
	struct tinywl_toplevel *toplevel = wl_container_of(listener, toplevel, unmap);

	/* Reset the cursor mode if the grabbed toplevel was unmapped. */
	if (toplevel == toplevel->server->grabbed_toplevel) {
		reset_cursor_mode(toplevel->server);
	}

#ifdef PS5WL_GUEST_WINDOW
	if (is_core_toplevel(toplevel)) {
		toplevel->server->guest_input.initialized = false;
		wlr_cursor_set_xcursor(toplevel->server->cursor,
			toplevel->server->cursor_mgr, "default");
	}
#endif
	toplevel_list_del(toplevel);
}

static void xdg_toplevel_commit(struct wl_listener *listener, void *data) {
#ifdef PS5WL_PS5
	struct ps5_safety_marker marker = ps5_safety_marker_enter("xdg_toplevel_commit");
#endif
	/* Called when a new surface state is committed. */
	struct tinywl_toplevel *toplevel = wl_container_of(listener, toplevel, commit);
#if defined(PS5WL_PS5) && defined(PS5WL_GUEST_WINDOW)
	if (toplevel->server->session != NULL && is_core_toplevel(toplevel))
		ps5_zc_scanout_guest_commit(toplevel->server->zc_scanout, toplevel->scene_tree,
			&toplevel->xdg_toplevel->base->surface->current);
#endif

	if (toplevel->xdg_toplevel->base->initial_commit) {
#ifdef PS5WL_PS5
		if (!wl_list_empty(&toplevel->server->outputs)) {
			struct tinywl_output *first = wl_container_of(
				toplevel->server->outputs.next, first, link);
			int width, height;
			wlr_output_effective_resolution(first->wlr_output, &width, &height);
			wlr_xdg_toplevel_set_size(toplevel->xdg_toplevel, width, height);
		}
		wlr_xdg_toplevel_set_maximized(toplevel->xdg_toplevel, true);
#else
		wlr_xdg_toplevel_set_size(toplevel->xdg_toplevel, 0, 0);
#endif
		/* xdg_toplevel.set_fullscreen may precede the first empty surface
		 * commit. Defer its configure until wlroots marks the role initialized. */
		if (toplevel->xdg_toplevel->requested.fullscreen) {
			apply_xdg_toplevel_fullscreen(toplevel);
		}
		wlr_log(WLR_INFO, "xdg toplevel initial commit app_id=%s",
			toplevel->xdg_toplevel->app_id ? toplevel->xdg_toplevel->app_id : "(unset)");
#ifdef PS5WL_GUEST_WINDOW
		/* A guest using only zero-copy images doesn't attach a wl_buffer to
		 * this surface, so wlroots won't map it to give it focus. The guest
		 * window belongs to the session even without a wl_shm buffer. */
		if (toplevel->server->session != NULL && is_core_toplevel(toplevel)) {
			toplevel_list_add(toplevel);
			apply_xdg_toplevel_fullscreen(toplevel);
			focus_toplevel(toplevel);
			guest_cursor_reenter(toplevel->server);
			wlr_log(WLR_INFO, "guest window adopted at initial commit (no buffer needed): keyboard focus given");
		}
#endif
	} else if (toplevel->xdg_toplevel->base->surface->current.buffer) {
#if defined(PS5WL_PS5) && defined(PS5WL_GUEST_WINDOW)
		PDISP_SHM_COMMIT(toplevel->server->session != NULL && is_core_toplevel(toplevel));
#endif
		if (++toplevel->commits == 1 || toplevel->commits % (60 * 15) == 0) {
			wlr_log(WLR_INFO, "client surface committed %dx%d count=%u app_id=%s title=%s",
				toplevel->xdg_toplevel->base->surface->current.width,
				toplevel->xdg_toplevel->base->surface->current.height,
				toplevel->commits, toplevel->xdg_toplevel->app_id ?
				toplevel->xdg_toplevel->app_id : "(unset)",
				toplevel->xdg_toplevel->title ? toplevel->xdg_toplevel->title : "(unset)");
		}
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
		if (toplevel->server->session != NULL && is_core_toplevel(toplevel)) {
			struct wlr_surface *surface = toplevel->xdg_toplevel->base->surface;
			struct wlr_buffer *buffer = surface->buffer ? &surface->buffer->base : NULL;
			wlr_log(WLR_INFO, "guest-presenter applied commit=%u buffer=%p locks=%zu "
					"size=%dx%d fullscreen=%u scene=%d,%d",
					toplevel->commits, (void *)buffer, buffer ? buffer->n_locks : 0,
					surface->current.width, surface->current.height,
					toplevel->fullscreen, toplevel->scene_tree->node.x,
					toplevel->scene_tree->node.y);
		}
#endif
	}
#ifdef PS5WL_PS5
	ps5_safety_marker_leave(marker);
#endif
}

static void xdg_toplevel_destroy(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("xdg_toplevel_destroy");
	/* Called when the xdg_toplevel is destroyed. */
	struct tinywl_toplevel *toplevel = wl_container_of(listener, toplevel, destroy);

	toplevel_list_del(toplevel);
#ifdef PS5WL_GUEST_WINDOW
	if (is_core_toplevel(toplevel))
		toplevel->server->guest_input.initialized = false;
#endif
	wl_list_remove(&toplevel->map.link);
	wl_list_remove(&toplevel->unmap.link);
	wl_list_remove(&toplevel->commit.link);
	wl_list_remove(&toplevel->destroy.link);
	wl_list_remove(&toplevel->request_move.link);
	wl_list_remove(&toplevel->request_resize.link);
	wl_list_remove(&toplevel->request_maximize.link);
	wl_list_remove(&toplevel->request_fullscreen.link);

	free(toplevel);
}

static void begin_interactive(struct tinywl_toplevel *toplevel,
		enum tinywl_cursor_mode mode, uint32_t edges) {
	/* This function sets up an interactive move or resize operation, where the
	 * compositor stops propagating pointer events to clients and instead
	 * consumes them itself, to move or resize windows. */
	struct tinywl_server *server = toplevel->server;

	server->grabbed_toplevel = toplevel;
	server->cursor_mode = mode;

	if (mode == TINYWL_CURSOR_MOVE) {
		server->grab_x = server->cursor->x - toplevel->scene_tree->node.x;
		server->grab_y = server->cursor->y - toplevel->scene_tree->node.y;
	} else {
		struct wlr_box *geo_box = &toplevel->xdg_toplevel->base->geometry;

		double border_x = (toplevel->scene_tree->node.x + geo_box->x) +
			((edges & WLR_EDGE_RIGHT) ? geo_box->width : 0);
		double border_y = (toplevel->scene_tree->node.y + geo_box->y) +
			((edges & WLR_EDGE_BOTTOM) ? geo_box->height : 0);
		server->grab_x = server->cursor->x - border_x;
		server->grab_y = server->cursor->y - border_y;

		server->grab_geobox = *geo_box;
		server->grab_geobox.x += toplevel->scene_tree->node.x;
		server->grab_geobox.y += toplevel->scene_tree->node.y;

		server->resize_edges = edges;
	}
}

static void xdg_toplevel_request_move(
		struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("xdg_request_move");
	/* This event is raised when a client would like to begin an interactive
	 * move, typically because the user clicked on their client-side
	 * decorations. Note that a more sophisticated compositor should check the
	 * provided serial against a list of button press serials sent to this
	 * client, to prevent the client from requesting this whenever they want. */
	struct tinywl_toplevel *toplevel = wl_container_of(listener, toplevel, request_move);
	begin_interactive(toplevel, TINYWL_CURSOR_MOVE, 0);
}

static void xdg_toplevel_request_resize(
		struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("xdg_request_resize");
	/* This event is raised when a client would like to begin an interactive
	 * resize, typically because the user clicked on their client-side
	 * decorations. Note that a more sophisticated compositor should check the
	 * provided serial against a list of button press serials sent to this
	 * client, to prevent the client from requesting this whenever they want. */
	struct wlr_xdg_toplevel_resize_event *event = data;
	struct tinywl_toplevel *toplevel = wl_container_of(listener, toplevel, request_resize);
	begin_interactive(toplevel, TINYWL_CURSOR_RESIZE, event->edges);
}

static void xdg_toplevel_request_maximize(
		struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("xdg_request_maximize");
	/* This event is raised when a client would like to maximize itself,
	 * typically because the user clicked on the maximize button on client-side
	 * decorations. tinywl doesn't support maximization, but to conform to
	 * xdg-shell protocol we still must send a configure.
	 * wlr_xdg_surface_schedule_configure() is used to send an empty reply.
	 * However, if the request was sent before an initial commit, we don't do
	 * anything and let the client finish the initial surface setup. */
	struct tinywl_toplevel *toplevel =
		wl_container_of(listener, toplevel, request_maximize);
	if (toplevel->xdg_toplevel->base->initialized) {
		wlr_xdg_surface_schedule_configure(toplevel->xdg_toplevel->base);
	}
}

static void apply_xdg_toplevel_fullscreen(struct tinywl_toplevel *toplevel) {
	bool fullscreen = toplevel->xdg_toplevel->requested.fullscreen;
#ifdef PS5WL_GUEST_WINDOW
	if (toplevel->server->session != NULL && is_core_toplevel(toplevel))
		fullscreen = true;
#endif
	if (fullscreen && !toplevel->fullscreen) {
		toplevel->restore_geometry = toplevel->xdg_toplevel->base->geometry;
		toplevel->restore_geometry.x = toplevel->scene_tree->node.x;
		toplevel->restore_geometry.y = toplevel->scene_tree->node.y;
	}
	struct wlr_output *output = toplevel->xdg_toplevel->requested.fullscreen_output;
	if (!output && !wl_list_empty(&toplevel->server->outputs)) {
		struct tinywl_output *first = wl_container_of(
			toplevel->server->outputs.next, first, link);
		output = first->wlr_output;
	}
	if (fullscreen && output) {
		int width, height;
		wlr_output_effective_resolution(output, &width, &height);
		wlr_xdg_toplevel_set_size(toplevel->xdg_toplevel, width, height);
		wlr_scene_node_set_position(&toplevel->scene_tree->node, 0, 0);
	} else if (toplevel->fullscreen) {
		wlr_xdg_toplevel_set_size(toplevel->xdg_toplevel,
			toplevel->restore_geometry.width, toplevel->restore_geometry.height);
		wlr_scene_node_set_position(&toplevel->scene_tree->node,
			toplevel->restore_geometry.x, toplevel->restore_geometry.y);
	}
	toplevel->fullscreen = fullscreen;
	wlr_xdg_toplevel_set_fullscreen(toplevel->xdg_toplevel, fullscreen);
}

static void xdg_toplevel_request_fullscreen(
		struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("xdg_request_fullscreen");
	struct tinywl_toplevel *toplevel =
		wl_container_of(listener, toplevel, request_fullscreen);
	(void)data;
	if (!toplevel->xdg_toplevel->base->initialized) {
		return; /* The initial empty commit will apply the requested state. */
	}
	apply_xdg_toplevel_fullscreen(toplevel);
}

static void server_new_xdg_toplevel(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("new_xdg_toplevel");
	/* This event is raised when a client creates a new toplevel (application window). */
	struct tinywl_server *server = wl_container_of(listener, server, new_xdg_toplevel);
	struct wlr_xdg_toplevel *xdg_toplevel = data;

	/* Allocate a tinywl_toplevel for this surface */
	struct tinywl_toplevel *toplevel = calloc(1, sizeof(*toplevel));
	toplevel->server = server;
	toplevel->xdg_toplevel = xdg_toplevel;
	toplevel->scene_tree =
		wlr_scene_xdg_surface_create(&toplevel->server->scene->tree, xdg_toplevel->base);
	toplevel->scene_tree->node.data = toplevel;
	xdg_toplevel->base->data = toplevel->scene_tree;

	/* Listen to the various events it can emit */
	toplevel->map.notify = xdg_toplevel_map;
	wl_signal_add(&xdg_toplevel->base->surface->events.map, &toplevel->map);
	toplevel->unmap.notify = xdg_toplevel_unmap;
	wl_signal_add(&xdg_toplevel->base->surface->events.unmap, &toplevel->unmap);
	toplevel->commit.notify = xdg_toplevel_commit;
	wl_signal_add(&xdg_toplevel->base->surface->events.commit, &toplevel->commit);

	toplevel->destroy.notify = xdg_toplevel_destroy;
	wl_signal_add(&xdg_toplevel->events.destroy, &toplevel->destroy);

	/* cotd */
	toplevel->request_move.notify = xdg_toplevel_request_move;
	wl_signal_add(&xdg_toplevel->events.request_move, &toplevel->request_move);
	toplevel->request_resize.notify = xdg_toplevel_request_resize;
	wl_signal_add(&xdg_toplevel->events.request_resize, &toplevel->request_resize);
	toplevel->request_maximize.notify = xdg_toplevel_request_maximize;
	wl_signal_add(&xdg_toplevel->events.request_maximize, &toplevel->request_maximize);
	toplevel->request_fullscreen.notify = xdg_toplevel_request_fullscreen;
	wl_signal_add(&xdg_toplevel->events.request_fullscreen, &toplevel->request_fullscreen);
}

static void xdg_popup_commit(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("xdg_popup_commit");
	/* Called when a new surface state is committed. */
	struct tinywl_popup *popup = wl_container_of(listener, popup, commit);

	if (popup->xdg_popup->base->initial_commit) {
		/* When an xdg_surface performs an initial commit, the compositor must
		 * reply with a configure so the client can map the surface.
		 * tinywl sends an empty configure. A more sophisticated compositor
		 * might change an xdg_popup's geometry to ensure it's not positioned
		 * off-screen, for example. */
		wlr_xdg_surface_schedule_configure(popup->xdg_popup->base);
	}
}

static void xdg_popup_destroy(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("xdg_popup_destroy");
	/* Called when the xdg_popup is destroyed. */
	struct tinywl_popup *popup = wl_container_of(listener, popup, destroy);

	wl_list_remove(&popup->commit.link);
	wl_list_remove(&popup->destroy.link);

	free(popup);
}

static void server_new_xdg_popup(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("new_xdg_popup");
	/* This event is raised when a client creates a new popup. */
	struct wlr_xdg_popup *xdg_popup = data;

	struct tinywl_popup *popup = calloc(1, sizeof(*popup));
	popup->xdg_popup = xdg_popup;

	/* We must add xdg popups to the scene graph so they get rendered. The
	 * wlroots scene graph provides a helper for this, but to use it we must
	 * provide the proper parent scene node of the xdg popup. To enable this,
	 * we always set the user data field of xdg_surfaces to the corresponding
	 * scene node. */
	struct wlr_xdg_surface *parent = wlr_xdg_surface_try_from_wlr_surface(xdg_popup->parent);
	assert(parent != NULL);
	struct wlr_scene_tree *parent_tree = parent->data;
	xdg_popup->base->data = wlr_scene_xdg_surface_create(parent_tree, xdg_popup->base);

	popup->commit.notify = xdg_popup_commit;
	wl_signal_add(&xdg_popup->base->surface->events.commit, &popup->commit);

	popup->destroy.notify = xdg_popup_destroy;
	wl_signal_add(&xdg_popup->events.destroy, &popup->destroy);
}

#ifdef PS5WL_PS5
#if PS5WL_TEST_SECONDS > 0
static int terminate_validation(void *data) {
	PS5WL_MARK_CALLBACK("terminate_validation");
	ps5log("bounded hardware validation timeout; wl_display_terminate request begin");
	wl_display_terminate(data);
	ps5log("wl_display_terminate request returned (validation)");
	return 0;
}
#endif
static void payload_log(enum wlr_log_importance importance, const char *fmt, va_list args) {
	if (importance > wlr_log_get_verbosity()) return;
	char line[1024];
	vsnprintf(line, sizeof(line), fmt, args);
	ps5log("%s", line);
}
#if !PS5WL_VIDEOOUT_ONLY
#ifdef PS5WL_PS5
/* wlroots parks just the surface commit when this backing is not ready. gpud's answer (idle_lock, fstat, malloc, socketpair per parked commit) comes from a
 * relay thread (backend/ps5/dmabuf_ready.c): the wlroots thread only dup()s the fd and makes a socketpair. */
static int gpud_ready_arm(int fd, void **watch, int *event_fd) {
	struct ps5wl_gpud_idle_watch *w = NULL;
	const int result = ps5wl_gpud_resource_ready_v1(fd, &w, event_fd);
	*watch = w;
	return result;
}
static int gpud_ready_try(int fd) {
	return ps5wl_gpud_resource_ready_try_v1(fd);
}
static void gpud_ready_cancel(void *watch) {
	ps5wl_gpud_resource_ready_cancel_v1(watch);
}
static struct ps5_dmabuf_ready *dmabuf_relay;
#endif
static bool gpud_started;
static void stop_gpu_daemon_locked(void) {
	if (!gpud_started) return;
	unsigned retries = 0;
	for (;;) {
		/* The stock Venus server joins context workers after the guest and
		 * vtest clients stop. Those workers can take longer than five seconds;
		 * preserve the watchdog grace while the progress-aware join waits. */
		ps5_safety_grace(45000);
		ps5log("gpud stop begin deadline_ms=5000%s", retries ? " (retry)" : "");
		int result = ps5wl_gpud_stop(5000);
		ps5log("gpud stop end rc=%d", result);
		if (!result) {
			gpud_started = false;
			return;
		}
		if (retries++ == 0 || retries % 10 == 0) {
			ps5log("gpud drain still refused after %u attempt(s): parking compositor with donor RAM owned; no HALT, RAM_RETURN, GPU/VideoOut teardown or native exit", retries);
			ps5log_flush_wait(250);
		}
		/* Neither a failed drain nor a watchdog deadline is evidence that
		 * device DMA stopped. Retry slowly, but never hand its pages to Sony. */
		ps5_safety_grace(45000);
		const struct timespec pause = {.tv_sec = 1};
		nanosleep(&pause, NULL);
	}
}
/* The session thread and the wlroots thread both stop it (the second finds it stopped). */
static pthread_mutex_t stop_gpu_daemon_mu = PTHREAD_MUTEX_INITIALIZER;
static void stop_gpu_daemon(void) {
	pthread_mutex_lock(&stop_gpu_daemon_mu);
	stop_gpu_daemon_locked();
	pthread_mutex_unlock(&stop_gpu_daemon_mu);
}
#endif
#if defined(PS5WL_SESSION) && PS5WL_SESSION
static void guest_cursor_device_destroy(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("guest_vptr_destroy");
	struct guest_cursor_device *device = wl_container_of(listener, device, destroy);
	(void)data;
	wl_list_remove(&device->motion_absolute.link);
	wl_list_remove(&device->destroy.link);
	wl_list_remove(&device->link);
	free(device);
}

static void guest_cursor_device_motion_absolute(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("guest_vptr_motion");
	PDISP_CURSOR_RECV();
	struct guest_cursor_device *device = wl_container_of(listener, device, motion_absolute);
	struct wlr_pointer_motion_absolute_event *event = data;
	struct tinywl_server *server = device->server;
	device->x = event->x;
	device->y = event->y;
	device->have_position = true;
	struct tinywl_toplevel *guest = guest_core_toplevel(server);
	if (!guest_cursor_owned(server) || guest == NULL ||
			wl_resource_get_client(guest->xdg_toplevel->base->surface->resource) != device->client)
		return;
	/* The visible cursor already follows the native pointer. The guest's MOVE_CURSOR lags several native samples, so an echo of
	 * a position we showed is dropped (it must neither pull the cursor back nor rebase guest_input and discard accumulated
	 * deltas); only a position we never sent is a guest-side warp, which the cursor and the logical pointer follow. */
	struct wlr_box layout;
	wlr_output_layout_get_box(server->output_layout, NULL, &layout);
	if (!ps5wl_cursor_follow_guest_moved(&server->cursor_follow, layout.x + event->x * layout.width,
			layout.y + event->y * layout.height, monotonic_ms()))
		return;
	wlr_cursor_warp_absolute(server->cursor, NULL, event->x, event->y);
	PDISP_CURSOR_APPLIED();
	ps5wl_guest_pointer_set(&server->guest_input, server->cursor->x, server->cursor->y,
		layout.x, layout.y, layout.width, layout.height);
}

static void guest_cursor_virtual_pointer_created(struct wl_listener *listener, void *data) {
	PS5WL_MARK_CALLBACK("guest_vptr_create");
	struct tinywl_server *server = wl_container_of(listener, server, guest_cursor_virtual_pointer);
	struct wlr_virtual_pointer_v1_new_pointer_event *event = data;
	if (event->suggested_seat != NULL && event->suggested_seat != server->seat)
		return;
	struct guest_cursor_device *device = calloc(1, sizeof(*device));
	if (device == NULL)
		return;
	device->server = server;
	device->client = wl_resource_get_client(event->new_pointer->resource);
	device->motion_absolute.notify = guest_cursor_device_motion_absolute;
	wl_signal_add(&event->new_pointer->pointer.events.motion_absolute,
		&device->motion_absolute);
	device->destroy.notify = guest_cursor_device_destroy;
	wl_signal_add(&event->new_pointer->pointer.base.events.destroy, &device->destroy);
	wl_list_insert(&server->guest_cursor_devices, &device->link);
	ps5log("guest-cursor: virtual pointer registered client=%p seat=%p",
		(void *)device->client, (void *)event->suggested_seat);
}
#endif
#else
static void virtual_keyboard_created(struct wl_listener *listener, void *data) {
	struct tinywl_server *server = wl_container_of(listener, server, virtual_keyboard);
	struct wlr_virtual_keyboard_v1 *keyboard = data;
	server_new_keyboard(server, &keyboard->keyboard.base);
	wlr_seat_set_capabilities(server->seat,
		WL_SEAT_CAPABILITY_KEYBOARD | WL_SEAT_CAPABILITY_POINTER);
}
static void virtual_pointer_created(struct wl_listener *listener, void *data) {
	struct tinywl_server *server = wl_container_of(listener, server, virtual_pointer);
	struct wlr_virtual_pointer_v1_new_pointer_event *event = data;
	server_new_pointer(server, &event->new_pointer->pointer.base);
	wlr_seat_set_capabilities(server->seat, WL_SEAT_CAPABILITY_POINTER |
		(wl_list_empty(&server->keyboards) ? 0 : WL_SEAT_CAPABILITY_KEYBOARD));
}
#endif
static void destroy_backend(struct wlr_backend *backend) {
	ps5wl_audio_stop();
#if defined(PS5WL_PS5) && !PS5WL_VIDEOOUT_ONLY
	stop_gpu_daemon();
#endif
	wlr_backend_destroy(backend);
}
#if defined(PS5WL_PS5) && !PS5WL_VIDEOOUT_ONLY
/* The installed native compositor and gpud share one process. Set the cache
 * path before either RADV or Zink is loaded, never in the Linux guest. Mesa's
 * PS5 winsys has a fallback outside our app tree when this variable is unset.
 * The cache is Mesa's database type with ONE part: a single index file and a
 * single data file under PS5WL_DATA_ROOT/cache, capped at 1 GiB, Mesa's own
 * default (a full cache evicts the half used longest ago: a pause of the
 * whole process while the data file is rewritten, so the cap bounds it; one
 * build's entries are ~150 MB, and every new build starts with its own, the
 * older builds' entries being dead until evicted: ten builds in five days
 * filled 460 MB, 71% of it dead; patch 0124 makes "longest ago" real time
 * across boots). The multi-file type creates, renames and
 * unlinks thousands of small files per run and the default database type
 * spreads over 50 parts: both are metadata writes on the console's /data that
 * a shader cache does not need. Nothing is written here at start: no probe
 * file, no fsync; a directory Mesa cannot use just leaves the caches off. */
static int configure_native_mesa_cache(void) {
	static const char root[] = PS5WL_DATA_ROOT;
	char cache[sizeof(PS5WL_DATA_ROOT "/") + 64] = PS5WL_DATA_ROOT "/cache";
	const char *name = getenv("PS5WL_MESA_CACHE_NAME");
	if (name) {
		size_t len = strspn(name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-");
		if (!len || len > 64 || name[len] || !strcmp(name, ".") || !strcmp(name, "..")) {
			ps5log("invalid PS5WL_MESA_CACHE_NAME; using default native Mesa cache");
		} else {
			memcpy(cache + sizeof(PS5WL_DATA_ROOT), name, len + 1);
		}
	}
	const char *reason = NULL;
	int error = 0;
	struct stat st;

	if (getuid() != geteuid() || getgid() != getegid()) {
		reason = "Mesa disables disk cache for mismatched real/effective credentials";
		goto refuse;
	}
	if (lstat(root, &st)) {
		error = errno;
		reason = "app root is missing or inaccessible";
		goto refuse;
	}
	if (!S_ISDIR(st.st_mode) ||
			(st.st_uid != geteuid() && st.st_uid != 0) ||
			(st.st_mode & 0022)) {
		error = EPERM;
		reason = "app root is symlinked or not owned/protected";
		goto refuse;
	}
	if (mkdir(cache, 0700) && errno != EEXIST) {
		error = errno;
		reason = "cannot create app cache directory";
		goto refuse;
	}
	if (lstat(cache, &st)) {
		error = errno;
		reason = "cannot inspect app cache directory";
		goto refuse;
	}
	if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid() ||
			(st.st_mode & 0077) || (st.st_mode & 0700) != 0700) {
		error = EPERM;
		reason = "app cache directory is not private and owned by this user";
		goto refuse;
	}
	if (access(cache, W_OK | X_OK)) {
		error = errno;
		reason = "app cache directory is not writable";
		goto refuse;
	}
	/* The cap is 2G: the database compacts to half of it when it is reached, dropping the oldest entries, and one BL4 load compiles ~10k pipelines (RADV) next to the Zink
	 * shaders of the same directory; at 1G a few games' worth of shaders were evicted by the next.  fe: shader-cache (fe_beacon.c) logs the size once a minute. */
	if (setenv("MESA_SHADER_CACHE_DIR", cache, 1) ||
			setenv("XDG_CACHE_HOME", cache, 1) ||
			setenv("MESA_DISK_CACHE_DATABASE", "1", 1) ||
			setenv("MESA_DISK_CACHE_MULTI_FILE", "0", 1) ||
			setenv("MESA_DISK_CACHE_DATABASE_NUM_PARTS", "1", 1) ||
			setenv("MESA_SHADER_CACHE_MAX_SIZE", "2G", 1) ||
			setenv("MESA_SHADER_CACHE_SHOW_STATS", PS5WL_MESA_CACHE_STATS ? "1" : "0", 1) ||
			setenv("MESA_SHADER_CACHE_DISABLE", "0", 1)) {
		error = errno;
		reason = "could not configure native Mesa cache environment";
		goto refuse;
	}
	/* A writable path does not establish a hit. Mesa reports real hits and
	 * misses when each native disk cache is destroyed, not at startup. */
	ps5log("native Mesa cache Zink+RADV requested path=%s private writable, database type 1 part max 2G, stats=%s (Mesa reports hits/misses at cache destroy); actual driver cache writes/reuse not yet verified",
			cache, PS5WL_MESA_CACHE_STATS ? "enabled" : "disabled");
	return 0;

refuse:
	/* The RADV PS5 winsys otherwise chooses /data/radv-shader-cache. A
	 * refusal must not silently redirect writes outside this app tree. */
	if (setenv("MESA_SHADER_CACHE_DISABLE", "1", 1)) {
		ps5log("native Mesa cache refused reason=%s errno=%d; cannot disable fallback errno=%d",
				reason, error, errno);
		return -1;
	}
	ps5log("native Mesa cache Zink+RADV refused reason=%s errno=%d; shader cache disabled",
			reason, error);
	return 0;
}
#endif

#ifdef PS5WL_PS5
#include "backend/ps5/native_cpu.h"
#endif

#ifdef PS5WL_PS5
/* The INPUT thread: a quit chord went unanswered by the wlroots thread for 1.5 s (backend/ps5/input.c chord_watch): a plain Quit, no prompt. */
static void ps5_input_quit_direct(void *data) {
	struct tinywl_server *server = data;
	if (server->st != NULL)
		ps5wl_st_quit(server->st, false);
}
#endif

/* ---- the session thread's hooks (session_thread.h); they run on that thread ---------------------------------------------------------------- */
/* How long the wlroots thread may take to answer a terminate request before the session thread ends the process without its teardown. */
#define ST_WLROOTS_ACK_MS 15000

static void st_signal_received(void *data, int signo) {
	(void)data;
#ifdef PS5WL_PS5
	ps5log("signal %s received; requesting guest shutdown", signo == SIGUSR1 ? "SIGUSR1" : signo == SIGTERM ? "SIGTERM" : "SIGINT");
#else
	(void)signo;
#endif
}

static bool st_gpu_queue_lost(void *data) {
	(void)data;
	return server_gpu_queue_lost();
}

#ifdef PS5WL_PS5
static void st_gpu_last_resort(void *data) {
	(void)data;
	/* Last resort, what the failed frame always did: a failed host-memory submit may still be in flight, so neither imports nor direct mappings are released here. */
	static const char failed[] = "STOP GPU lost and the guest did not stop; preserving GPU mappings\n";
	ps5log("GPU lost: the guest did not stop after Force off; ending the process");
	ps5log_emergency_write(failed, sizeof(failed) - 1);
	ps5log_flush_wait(250);
	ps5_process_exit(2);
}
#endif

static void st_stop_services(void *data) {
	(void)data;
	ps5wl_audio_stop();
#if defined(PS5WL_PS5) && !PS5WL_VIDEOOUT_ONLY
	stop_gpu_daemon();
#endif
}

static void st_exit_process(void *data, int status) {
	(void)data;
#ifdef PS5WL_PS5
	ps5log("session thread: ending the process status=%d", status);
	ps5log_flush_wait(250);
	ps5_process_exit(status);
#else
	exit(status);
#endif
}

static void st_session_closed(void *data) {
	(void)data;
	write_session_result();
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
	ps5wl_session_diag_cleanup();
#endif
}

#ifdef PS5WL_PS5
static void st_thread_init(void *data, struct ps5wl_st *st, struct wl_event_loop *loop) {
	struct tinywl_server *server = data;
	if (ps5_safety_thread_stack(7))
		ps5log("session thread sigaltstack failed errno=%d", errno);
	ps5log("session thread: running");
#if defined(PS5WL_SESSION) && PS5WL_SESSION
	if (!ps5wl_st_has_session(st))
		return;
	/* Attach/donate/BOOT own the session on one worker; a second, depth-one diagnostics worker handles all guest ring reads, snapshots and
	 * SPAWN/WAIT operations. Their timers and completion descriptors live on this thread's loop. */
	int diag_rc = ps5wl_session_diag_start(loop);
	/* Keep the core-ring drain independent of the Wayland loop. */
	if (!diag_rc)
		ps5log_set_tick(ps5wl_session_diag_request);
	if (diag_rc) {
		wlr_log(WLR_ERROR, "guest-console: worker unavailable rc=%d; refusing session start", diag_rc);
		ps5wl_st_end(st);
		return;
	}
	server->guest_log_timer = wl_event_loop_add_timer(loop, guest_log_tick, server);
	if (server->guest_log_timer == NULL || wl_event_source_timer_update(server->guest_log_timer, 1000) < 0) {
		wlr_log(WLR_ERROR, "guest-console: cannot start pre-BOOT ring drain");
		ps5wl_st_end(st);
		return;
	}
	server->session_start_normal_deadline = ps5_safety_phase_begin(900000);
	server->session_start_job = ps5wl_session_start_async(loop, ps5wl_st_session(st), session_start_finished, server);
	if (server->session_start_job == NULL) {
		ps5_safety_phase_end(server->session_start_normal_deadline);
		wlr_log(WLR_ERROR, "guest session worker unavailable; failing closed (no plain-compositor fallback)");
		ps5wl_st_end(st);
		return;
	}
	ps5wl_st_set_start_job(st, server->session_start_job);
#else
	(void)server;
	(void)st;
	(void)loop;
#endif
}

#if defined(PS5WL_SESSION) && PS5WL_SESSION
static void st_session_closing(void *data) {
	struct tinywl_server *server = data;
	if (server->guest_log_timer != NULL) {
		wl_event_source_remove(server->guest_log_timer);
		server->guest_log_timer = NULL;
	}
	ps5wl_session_final_log_drain();
}

static void st_start_job_join(void *data, void *job) {
	struct tinywl_server *server = data;
	/* A Quit or validation deadline ended the session during startup. Refuse process exit until the BOOT worker has returned. */
	ps5log("BOOT worker join begin; retaining core/donation/VideoOut");
	ps5wl_session_start_job_destroy(job);
	ps5log("BOOT worker join end");
	server->session_start_job = NULL;
	ps5log("watchdog BOOT HALT wait begin");
	ps5_safety_phase_end(server->session_start_normal_deadline);
	ps5log("watchdog BOOT HALT wait end");
}
#endif
#endif

#ifndef PS5WL_PS5
/* Host tests: the wlroots thread is stuck for PS5WL_TEST_MAIN_STALL_MS, as it is in a wedged GPU call (tests/quit-session.py). */
static int test_main_stall(void *data) {
	const unsigned ms = (unsigned)(uintptr_t)data;
	wlr_log(WLR_INFO, "test: the wlroots thread stalls for %u ms", ms);
	const struct timespec stall = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
	nanosleep(&stall, NULL);
	wlr_log(WLR_INFO, "test: the wlroots thread is back");
	return 0;
}
#endif

static int compositor_main(int argc, char *argv[]) {
	int exit_status = 0;
#ifdef PS5WL_PS5
	if (ps5log_init("ps5wl-compositor", PS5WL_LOG_PORT)) return 1;
	{
		char identity[256];
		ps5wl_build_identity(identity, sizeof(identity));
		ps5log("%s", identity);   /* the first line of every log: which launcher, kernel and frontend wrote it */
	}
	/* The TCP ring and connected PC collector receive every log record.
	 * Fatal handlers send directly to nonblocking sockets without disk I/O. */
#if PS5WL_PF
	ps5pf_init("comp");
#endif
	ps5wl_native_cpu_start();
	ps5log("compositor entry pid=%d uid=%d; initializing wlroots logger", getpid(), getuid());
	ps5log("log archive is the PC's TCP collector; console disk logging disabled");
	/* Descriptor 2 is inherited from the launcher and may have no reader.
	 * Mesa/RADV write there: drain it in-process and forward every line over TCP. */
	char stderr_was[64];
	if (ps5log_drain_stderr(stderr_was, sizeof(stderr_was)))
		ps5log("stderr drain failed errno=%d; descriptor 2 unchanged (%s)", errno, stderr_was);
	else
		ps5log("stderr drained in-process (descriptor 2 was %s)", stderr_was);
#ifdef PS5WL_RADV_DEBUG
	/* Build knob (GPU_RADV_DEBUG, default empty = untouched): RADV reads it when a Vulkan instance is created, which is after this. */
	if (PS5WL_RADV_DEBUG[0] != '\0') {
		setenv("RADV_DEBUG", PS5WL_RADV_DEBUG, 1);
		ps5log("RADV_DEBUG=%s (build knob GPU_RADV_DEBUG)", PS5WL_RADV_DEBUG);
	}
#endif
#if defined(PS5WL_SESSION) && PS5WL_SESSION && !PS5WL_VIDEOOUT_ONLY && PS5WL_TEST_SECONDS > 0
	int64_t pool = sceKernelGetDirectMemorySize(), first = -1;
	size_t available = 0;
	int pool_rc = pool > 0 ?
			sceKernelAvailableDirectMemorySize(0, pool, 0x4000, &first, &available) : -1;
	/* Hardware validation refuses a title with old allocations still owned. */
	ps5log("foreground direct memory pool %lld bytes, available %lld bytes rc=%d",
			(long long)pool, pool_rc == 0 ? (long long)available : -1LL, pool_rc);
	if (pool_rc != 0 || pool <= 0 || available != (uint64_t)pool) {
		ps5log("foreground direct memory not fully available; refusing guest startup before attach");
		ps5log_flush_wait(500);
		return 1;
	}
#endif
	ps5log_flush_wait(500);
	wlr_log_init(WLR_INFO, payload_log);
	ps5log("wlroots logger initialized");
#else
	wlr_log_init(WLR_DEBUG, NULL);
	{
		char identity[256];
		ps5wl_build_identity(identity, sizeof(identity));
		wlr_log(WLR_INFO, "%s", identity);
	}
#endif
	char config_error[256];
	int config_rc = ps5wl_runtime_load(config_error, sizeof(config_error));
	if (config_rc) {
		wlr_log(WLR_ERROR, "%s: %s", config_error, strerror(-config_rc));
		return 1;
	}
	const char *runtime_dir = ps5wl_runtime.socket_dir;
	if (*runtime_dir && ((mkdir(runtime_dir, 0700) && errno != EEXIST) ||
			setenv("PS5WL_RUNTIME_DIR", runtime_dir, 1) || setenv("XDG_RUNTIME_DIR", runtime_dir, 1))) {
		wlr_log(WLR_ERROR, "cannot prepare socket directory %s: %s", runtime_dir, strerror(errno));
		return 1;
	}
#ifdef PS5WL_PS5
	if (!*runtime_dir) {
		runtime_dir = "/system_tmp";
		if (setenv("XDG_RUNTIME_DIR", runtime_dir, 1))
			return 1;
	}
	/* Keep RADV's split heaps rather than changing Venus's heap layout: one unified heap made
	 * every memory type device-local and broke the scanout image export (pf74, no display). */
	char override_vram[16];
	snprintf(override_vram, sizeof(override_vram), "%u", ps5wl_radv_vram_mib());
	if (setenv("override_vram_size", override_vram, 1)) {
		ps5log("cannot set override_vram_size errno=%d", errno);
		return 1;
	}
	ps5log("RADV device-local target %u MiB (override_vram_size=%s MiB)",
		ps5wl_runtime.vram_mib, override_vram);
	{
		/* The title's flexible partition (param.json kernel.flexibleMemorySize): heap, stacks and RADV SHM come from it. */
		extern int sceKernelConfiguredFlexibleMemorySize(size_t *size);
		extern int sceKernelAvailableFlexibleMemorySize(size_t *size);
		size_t configured = 0, available = 0;
		int crc = sceKernelConfiguredFlexibleMemorySize(&configured);
		int arc = sceKernelAvailableFlexibleMemorySize(&available);
		ps5log("flexible memory configured=%zu rc=%#x available=%zu rc=%#x", configured, (unsigned)crc, available,
				(unsigned)arc);
	}
#if !PS5WL_VIDEOOUT_ONLY
	/* Mesa's DRI path reads this exact lowercase option at context creation.
	 * Do not stall native virgl workers in egl unbind/GLthread drain. */
	if (setenv("mesa_glthread", "false", 1)) {
		ps5log("cannot disable native Mesa GLthread errno=%d", errno);
		return 1;
	}
	ps5log("native Mesa GLthread disabled (mesa_glthread=false)");
	/* No gallium threaded context (u_threaded_context) for gpud's Zink contexts.  It removes a crash class: all five R45b compositor SIGSEGVs
	 * were in Zink under the threaded context's tc_batch_execute (zink_resource_memory_barrier / zink_update_barriers,
	 * zink_resource_image_barrier_general, zink_blit, transfer_unmap).  vrend binds a context and fences every request, which drains the
	 * threaded context anyway (tc_flush -> _tc_sync -> tc_batch_execute), so it buys little overlap here.  It is NOT the fix for the heap
	 * growth: R52 run 2 grew the anonymous map as fast with it off (r4s4r52-evidence/analysis-run2.md).  Mesa reads GALLIUM_THREAD at every
	 * context creation. */
	if (setenv("GALLIUM_THREAD", "0", 1)) {
		ps5log("cannot disable the native gallium threaded context errno=%d", errno);
		return 1;
	}
	ps5log("native gallium threaded context disabled (GALLIUM_THREAD=0)");
	if (configure_native_mesa_cache() < 0)
		return 1;
#endif
#endif
#ifdef PS5WL_PS5
	/* elfldr payloads have no argc/argv contract; never call getopt on them. */
	(void)argc;
	(void)argv;
	const char *backend = "ps5";
	char wayland_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
	snprintf(wayland_path, sizeof(wayland_path), "%s/wayland-0", runtime_dir);
	const char *socket_name = wayland_path;
#else
	char *startup_cmd = NULL;
	const char *backend = getenv("PS5WL_BACKEND");
	const char *socket_name = NULL;
	if (backend == NULL) {
		backend = getenv("WLR_BACKENDS");
	}
	if (backend == NULL) {
		backend = "headless";
	}

	int c;
	while ((c = getopt(argc, argv, "b:d:s:h")) != -1) {
		switch (c) {
		case 'b':
			backend = optarg;
			break;
		case 'd':
			socket_name = optarg;
			break;
		case 's':
			startup_cmd = optarg;
			break;
		default:
			fprintf(c == 'h' ? stdout : stderr,
				"Usage: %s [-b headless|wayland] [-d socket] [-s startup command]\n",
				argv[0]);
			return c == 'h' ? 0 : 1;
		}
	}
	if (optind < argc ||
			(strcmp(backend, "headless") != 0 && strcmp(backend, "wayland") != 0)) {
		fprintf(stderr, "Invalid backend or positional arguments\n");
		return 1;
	}
#endif
	if (setenv("WLR_BACKENDS", backend, true) < 0 ||
			(getenv("WLR_RENDERER") == NULL && setenv("WLR_RENDERER", "pixman", true) < 0)) {
		perror("setenv");
		return 1;
	}

	struct tinywl_server server = {0};
#ifdef PS5WL_PS5
	ps5log("creating Wayland display");
#endif
	/* The Wayland display is managed by libwayland. It handles accepting
	 * clients from the Unix socket, managing Wayland globals, and so on. */
	server.wl_display = wl_display_create();
	if (server.wl_display == NULL) {
		wlr_log(WLR_ERROR, "wl_display_create failed errno=%d (%s)", errno, strerror(errno));
		return 1;
	}
#ifdef PS5WL_PS5
	ps5log("Wayland display created");
#endif
	struct wl_event_loop *loop = wl_display_get_event_loop(server.wl_display);
#ifdef PS5WL_PS5
	if (ps5_safety_init(loop)) {
		ps5log("fatal-handler/watchdog initialization failed errno=%d", errno);
		return 1;
	}
#endif
#if defined(PS5WL_PS5) && !PS5WL_VIDEOOUT_ONLY
	ps5_safety_grace(30000);
	char vtest_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
	char render_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
	struct ps5wl_gpud_config gpu_config = {0};
#if defined(PS5WL_SESSION) && PS5WL_SESSION && defined(LKL_DMEMPOOL_QUERY_BO)
	gpu_config.direct_available = venus_direct_available;
	gpu_config.direct_register = venus_direct_register;
	gpu_config.direct_release = venus_direct_release;
#endif
#if defined(PS5WL_SESSION) && PS5WL_SESSION && defined(LKL_BALLOON_GET)
	gpu_config.balloon_ctl = balloon_core_ctl;
#endif
	ps5wl_gpud_set_guest_clock(gpud_guest_now_ns);
	if (*ps5wl_runtime.socket_dir) {
		snprintf(vtest_path, sizeof(vtest_path), "%s/ps5wl-gpu-0", runtime_dir);
		snprintf(render_path, sizeof(render_path), "%s/ps5wl-gpu-lkl", runtime_dir);
		gpu_config.vtest_path = getenv("VTEST_SOCKET_NAME");
		if (gpu_config.vtest_path == NULL)
			gpu_config.vtest_path = vtest_path;
		gpu_config.render_path = render_path;
	}
	int gpu_result = ps5wl_gpud_start(&gpu_config);
	gpud_started = gpu_result == 0;
	ps5log("gpud start result=%d; renderer selected separately", gpu_result);
#endif
#ifdef PS5WL_PS5
	{
		struct ps5_input_hooks hooks = { .quit_request = quit_prompt_request, .modal = quit_prompt_modal,
			.key_action = ps5_input_key_action, .quit_direct = ps5_input_quit_direct, .data = &server };
#if defined(PS5WL_SESSION) && PS5WL_SESSION
		hooks.lane_post = ps5_lane_post;
		hooks.lane_pad_present = ps5_lane_pad_present;
		hooks.lane_pad_rumble = ps5_lane_pad_rumble;
#endif
		ps5_input_set_hooks(&hooks);
	}
	server.backend = ps5_backend_create(server.wl_display);
#else
	server.backend = wlr_backend_autocreate(wl_display_get_event_loop(server.wl_display), NULL);
#endif
	if (server.backend == NULL) {
		wlr_log(WLR_ERROR, "failed to create wlr_backend");
#ifdef PS5WL_PS5
		ps5log_flush_wait(10000);
#endif
		return 1;
	}
#if defined(PS5WL_PS5) && PS5WL_VIDEOOUT_ONLY
	if (!wlr_backend_start(server.backend)) {
		destroy_backend(server.backend); return 1;
	}
	struct wl_event_source *stage_timeout = wl_event_loop_add_timer(loop,
		terminate_validation, server.wl_display);
	if (!stage_timeout || wl_event_source_timer_update(stage_timeout, PS5WL_TEST_SECONDS * 1000)) {
		destroy_backend(server.backend); return 1;
	}
	ps5log("VIDEOOUT_ONLY running %ds; no clients, input or renderer", PS5WL_TEST_SECONDS);
	ps5log("VIDEOOUT_ONLY wl_display_run begin");
	struct ps5_safety_marker validation_eventloop_marker = ps5_safety_marker_enter("wl_display_dispatch");
#if PS5WL_PF && PS5WL_VIDEOOUT_ONLY
	ps5wl_pf_epoll_register(wl_event_loop_get_fd(loop));
#endif
	wl_display_run(server.wl_display);
	ps5_safety_marker_leave(validation_eventloop_marker);
	ps5log("VIDEOOUT_ONLY wl_display_run returned; VideoOut teardown begin");
	destroy_backend(server.backend);
	ps5log("VIDEOOUT_ONLY VideoOut teardown end");
	wl_event_source_remove(stage_timeout);
	wl_event_source_remove(sigint); wl_event_source_remove(sigterm);
	wl_display_destroy(server.wl_display);
	ps5log("VIDEOOUT_ONLY clean teardown"); ps5log_flush_wait(1000);
	return 0;
#endif

	/* PS5 has no DRM fd: construct Vulkan over the process-shared RADV.
	 * Host builds retain wlroots' existing renderer selection. */
#ifdef PS5WL_PS5
	bool gpu_renderer = false;
	server.renderer = ps5_renderer_create(&gpu_renderer);
#else
	server.renderer = wlr_renderer_autocreate(server.backend);
#endif
	if (server.renderer == NULL) {
		wlr_log(WLR_ERROR, "failed to create wlr_renderer");
		destroy_backend(server.backend);
		wl_display_destroy(server.wl_display);
		return 1;
	}
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
	if (!gpu_renderer) {
		ps5log("zero-copy PS5 session requires Vulkan; refusing CPU renderer before BOOT");
		wlr_renderer_destroy(server.renderer);
		ps5_renderer_finish();
		destroy_backend(server.backend);
		wl_display_destroy(server.wl_display);
		return 1;
	}
#endif
#if defined(PS5WL_PS5) && PS5WL_PF
	if (gpu_renderer) {
		pcomp_radv_init();
		wlr_vk_renderer_pf_init(server.renderer, pcomp_submit_begin, pcomp_submit_end);
	}
#ifdef PS5WL_GUEST_WINDOW
	pcomp_shm_init(&server);
#endif
#endif
	wlr_renderer_init_wl_display(server.renderer, server.wl_display);
#ifdef PS5WL_PS5
	ps5_backend_set_render(server.backend, server.renderer, server_render_done, &server);
#endif

	/* A Linux guest (LKL) draws with Venus and presents through zwp_linux_dmabuf_v1. Its "dma-bufs" are shared-memory objects (the guest GPU's blobs, plan 3.11),
	 * this compositor has no DRM device, and a renderer that can import DMA-BUF already got the stock global above: offer the global without one. The buffers
	 * are read like wl_shm pixels; a PS5 surface commit is parked until this buffer's prior GPU work is ready. main_device is the number a
	 * Linux guest gives its first render node (makedev(226, 128) in Linux's encoding), only reported to clients. */
	if (wlr_renderer_get_drm_fd(server.renderer) < 0 && !getenv("PS5WL_NO_LINUX_DMABUF")) {
#ifdef PS5WL_PS5
		{
			const struct ps5_dmabuf_ready_ops relay_ops = { .arm = gpud_ready_arm, .cancel = gpud_ready_cancel, .try_ready = gpud_ready_try };
			dmabuf_relay = ps5_dmabuf_ready_create(&relay_ops);
			if (dmabuf_relay) ps5_dmabuf_ready_set_default(dmabuf_relay);
			else wlr_log(WLR_ERROR, "dmabuf ready relay unavailable: dmabuf commits are not parked");
		}
#endif
		const struct wlr_drm_format_set *pixels =
			wlr_renderer_get_texture_formats(server.renderer, WLR_BUFFER_CAP_DATA_PTR);
		struct wlr_linux_dmabuf_v1 *dmabuf = pixels == NULL ? NULL :
			wlr_linux_dmabuf_v1_create_host_memory_ready_v1(server.wl_display, 4, (dev_t)0xE280, pixels,
#ifdef PS5WL_PS5
				dmabuf_relay ? ps5_dmabuf_ready_arm : NULL, dmabuf_relay ? ps5_dmabuf_ready_cancel : NULL);
#else
				NULL, NULL);
#endif
		if (dmabuf == NULL) {
			wlr_log(WLR_ERROR, "linux-dmabuf (host memory) unavailable");
		}
	}

	/* Vulkan targets are the three registered VideoOut buffers themselves.
	 * Pixman retains linear SHM buffers and the backend's damage tile copy. */
#ifdef PS5WL_PS5
	server.allocator = gpu_renderer ? ps5_allocator_create(server.backend) :
		wlr_allocator_autocreate(server.backend, server.renderer);
#else
	server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
#endif
	if (server.allocator == NULL) {
		wlr_log(WLR_ERROR, "failed to create wlr_allocator");
#ifdef PS5WL_PS5
		ps5_backend_set_render(server.backend, NULL, NULL, NULL);
#endif
		wlr_renderer_destroy(server.renderer);
#ifdef PS5WL_PS5
		ps5_renderer_finish();
#endif
		destroy_backend(server.backend);
		wl_display_destroy(server.wl_display);
		return 1;
	}

	/* This creates some hands-off wlroots interfaces. The compositor is
	 * necessary for clients to allocate surfaces, the subcompositor allows to
	 * assign the role of subsurfaces to surfaces and the data device manager
	 * handles the clipboard. Each of these wlroots interfaces has room for you
	 * to dig your fingers in and play with their behavior if you want. Note that
	 * the clients cannot set the selection directly without compositor approval,
	 * see the handling of the request_set_selection event below.*/
	server.compositor = wlr_compositor_create(server.wl_display, 5, server.renderer);
	server.renderer_lost.notify = server_renderer_lost;
	wl_signal_add(&server.renderer->events.lost, &server.renderer_lost);
	server.renderer_recover_timer = wl_event_loop_add_timer(loop, server_recover_renderer, &server);
	if (server.renderer_recover_timer == NULL) {
		wlr_log(WLR_ERROR, "renderer recovery timer unavailable");
		return 1;
	}
	wlr_subcompositor_create(server.wl_display);
	wlr_data_device_manager_create(server.wl_display);
	wlr_screencopy_manager_v1_create(server.wl_display);
	/* wp_viewporter: Wine's Wayland driver refuses to start without it ("Wayland compositor doesn't support wp_viewporter"); the scene graph
	 * already honours the viewport of a committed surface. */
	wlr_viewporter_create(server.wl_display);
	/* nested gamescope needs wp_presentation + relative pointer + pointer constraints (see struct tinywl_server) */
	server.presentation = wlr_presentation_create(server.wl_display, server.backend, 2);
	server.relative_pointer = wlr_relative_pointer_manager_v1_create(server.wl_display);
	server.pointer_constraints = wlr_pointer_constraints_v1_create(server.wl_display);
	if (server.presentation == NULL || server.relative_pointer == NULL || server.pointer_constraints == NULL) {
		wlr_log(WLR_ERROR, "presentation/relative-pointer/pointer-constraints globals unavailable");
		return 1;
	}
	wl_list_init(&server.constraint_destroy.link);
	server.new_constraint.notify = server_new_constraint;
	wl_signal_add(&server.pointer_constraints->events.new_constraint, &server.new_constraint);

	/* Creates an output layout, which a wlroots utility for working with an
	 * arrangement of screens in a physical layout. */
	server.output_layout = wlr_output_layout_create(server.wl_display);

	/* Configure a listener to be notified when new outputs are available on the
	 * backend. */
	wl_list_init(&server.outputs);
	server.new_output.notify = server_new_output;
	wl_signal_add(&server.backend->events.new_output, &server.new_output);

	/* Create a scene graph. This is a wlroots abstraction that handles all
	 * rendering and damage tracking. All the compositor author needs to do
	 * is add things that should be rendered to the scene graph at the proper
	 * positions and then call wlr_scene_output_commit() to render a frame if
	 * necessary.
	 */
#ifdef PS5WL_PS5
	/* SHM client scanout cannot bypass the renderer: composition is the
	 * Vulkan path, into our backend-owned registered host-memory targets. */
	if (gpu_renderer && setenv("WLR_SCENE_DISABLE_DIRECT_SCANOUT", "1", true) < 0) {
		ps5log("failed to require GPU composition errno=%d", errno);
		return 1;
	}
#endif
	server.scene = wlr_scene_create();
	server.scene_layout = wlr_scene_attach_output_layout(server.scene, server.output_layout);
	server.core_app_id = getenv("PS5WL_CORE_APP_ID");
	if (server.core_app_id == NULL) {
		server.core_app_id = "org.lkl.display";     /* core/dev/dev_gpu_wl.c: the guest's display surface */
	}
#ifdef PS5WL_PS5
	/* A private import of the already-rendered RADV image, not the old
	 * readback/SHM presenter. No unvalidated guest physical address is mapped:
	 * gpud must vouch for the descriptor and retain its export first. */
	server.zc_scanout = ps5_zc_scanout_create(server.wl_display,
		server.backend, server.renderer, server.scene);
	if (server.zc_scanout == NULL) {
		ps5log("zero-copy scanout global unavailable; refusing PS5 compositor");
		return 1;
	}
#endif
	server.quit_prompt = ps5wl_quit_prompt_create(server.scene, server.output_layout);
	if (server.quit_prompt == NULL) {
		wlr_log(WLR_ERROR, "quit prompt unavailable; the quit keys will quit without asking");
	}

	/* Set up xdg-shell version 3. The xdg-shell is a Wayland protocol which is
	 * used for application windows. For more detail on shells, refer to
	 * https://drewdevault.com/2018/07/29/Wayland-shells.html.
	 */
	wl_list_init(&server.toplevels);
	server.xdg_shell = wlr_xdg_shell_create(server.wl_display, 3);
	server.new_xdg_toplevel.notify = server_new_xdg_toplevel;
	wl_signal_add(&server.xdg_shell->events.new_toplevel, &server.new_xdg_toplevel);
	server.new_xdg_popup.notify = server_new_xdg_popup;
	wl_signal_add(&server.xdg_shell->events.new_popup, &server.new_xdg_popup);

	/*
	 * Creates a cursor, which is a wlroots utility for tracking the cursor
	 * image shown on screen.
	 */
	server.cursor = wlr_cursor_create();
	wlr_cursor_attach_output_layout(server.cursor, server.output_layout);

	/* Creates an xcursor manager, another wlroots utility which loads up
	 * Xcursor themes to source cursor images from and makes sure that cursor
	 * images are available at all scale factors on the screen (necessary for
	 * HiDPI support). */
	server.cursor_mgr = wlr_xcursor_manager_create(NULL, 24);

	/*
	 * wlr_cursor *only* displays an image on screen. It does not move around
	 * when the pointer moves. However, we can attach input devices to it, and
	 * it will generate aggregate events for all of them. In these events, we
	 * can choose how we want to process them, forwarding them to clients and
	 * moving the cursor around. More detail on this process is described in
	 * https://drewdevault.com/2018/07/17/Input-handling-in-wlroots.html.
	 *
	 * And more comments are sprinkled throughout the notify functions above.
	 */
	server.cursor_mode = TINYWL_CURSOR_PASSTHROUGH;
	server.cursor_motion.notify = server_cursor_motion;
	wl_signal_add(&server.cursor->events.motion, &server.cursor_motion);
	server.cursor_motion_absolute.notify = server_cursor_motion_absolute;
	wl_signal_add(&server.cursor->events.motion_absolute,
			&server.cursor_motion_absolute);
	server.cursor_button.notify = server_cursor_button;
	wl_signal_add(&server.cursor->events.button, &server.cursor_button);
	server.cursor_axis.notify = server_cursor_axis;
	wl_signal_add(&server.cursor->events.axis, &server.cursor_axis);
	server.cursor_frame.notify = server_cursor_frame;
	wl_signal_add(&server.cursor->events.frame, &server.cursor_frame);

	/*
	 * Configures a seat, which is a single "seat" at which a user sits and
	 * operates the computer. This conceptually includes up to one keyboard,
	 * pointer, touch, and drawing tablet device. We also rig up a listener to
	 * let us know when new input devices are available on the backend.
	 */
	wl_list_init(&server.keyboards);
	server.new_input.notify = server_new_input;
	wl_signal_add(&server.backend->events.new_input, &server.new_input);
	server.seat = wlr_seat_create(server.wl_display, "seat0");
	server.keyboard_focus_change.notify = keyboard_focus_changed;
	wl_signal_add(&server.seat->keyboard_state.events.focus_change,
		&server.keyboard_focus_change);
	server.request_cursor.notify = seat_request_cursor;
	wl_signal_add(&server.seat->events.request_set_cursor,
			&server.request_cursor);
	server.pointer_focus_change.notify = seat_pointer_focus_change;
	wl_signal_add(&server.seat->pointer_state.events.focus_change,
			&server.pointer_focus_change);
	server.request_set_selection.notify = seat_request_set_selection;
	wl_signal_add(&server.seat->events.request_set_selection,
			&server.request_set_selection);
#ifndef PS5WL_PS5
	struct wlr_virtual_keyboard_manager_v1 *vkeyboard =
		wlr_virtual_keyboard_manager_v1_create(server.wl_display);
	struct wlr_virtual_pointer_manager_v1 *vpointer =
		wlr_virtual_pointer_manager_v1_create(server.wl_display);
	server.virtual_keyboard.notify = virtual_keyboard_created;
	wl_signal_add(&vkeyboard->events.new_virtual_keyboard, &server.virtual_keyboard);
	server.virtual_pointer.notify = virtual_pointer_created;
	wl_signal_add(&vpointer->events.new_virtual_pointer, &server.virtual_pointer);
#elif defined(PS5WL_SESSION) && PS5WL_SESSION
	wl_list_init(&server.guest_cursor_devices);
	struct wlr_virtual_pointer_manager_v1 *guest_vpointer =
		wlr_virtual_pointer_manager_v1_create(server.wl_display);
	if (guest_vpointer == NULL) {
		ps5log("guest-cursor: cannot advertise virtual pointer manager");
		destroy_backend(server.backend);
		return 1;
	}
	server.guest_cursor_virtual_pointer.notify = guest_cursor_virtual_pointer_created;
	wl_signal_add(&guest_vpointer->events.new_virtual_pointer,
		&server.guest_cursor_virtual_pointer);
#endif

	/* Add a Unix socket to the Wayland display. */
	const char *socket = socket_name;
	if (socket_name != NULL) {
		if (wl_display_add_socket(server.wl_display, socket_name) < 0) {
			socket = NULL;
		}
	} else {
		socket = wl_display_add_socket_auto(server.wl_display);
	}
	if (!socket) {
		destroy_backend(server.backend);
		return 1;
	}

	/* Start the backend. This will enumerate outputs and inputs, become the DRM
	 * master, etc */
	if (!wlr_backend_start(server.backend)) {
		destroy_backend(server.backend);
		wl_display_destroy(server.wl_display);
		return 1;
	}
	if (ps5wl_audio_start() < 0) {
		wlr_log(WLR_ERROR, "embedded PulseAudio worker failed to start; compositor remains available");
	}
	wlr_cursor_set_xcursor(server.cursor, server.cursor_mgr, "default");
#ifdef PS5WL_PS5
	wlr_cursor_warp_closest(server.cursor, NULL, 960, 540);
#endif
#if defined(PS5WL_PS5) && PS5WL_TEST_SECONDS > 0
	struct wl_event_source *test_timeout = wl_event_loop_add_timer(loop,
		terminate_validation, server.wl_display);
	wl_event_source_timer_update(test_timeout, PS5WL_TEST_SECONDS * 1000);
	ps5log("bounded hardware validation shutdown in %d seconds", PS5WL_TEST_SECONDS);
#endif

	/* Set the WAYLAND_DISPLAY environment variable to our socket and run the
	 * startup command if requested. */
setenv("WAYLAND_DISPLAY", socket, true);
#if defined(PS5WL_PS5) && (!defined(PS5WL_SESSION) || !PS5WL_SESSION)
	ps5_autostart();
#elif !defined(PS5WL_PS5)
	if (startup_cmd && fork() == 0) {
		execl("/bin/sh", "/bin/sh", "-c", startup_cmd, (void *)NULL);
		perror("exec startup command");
		_exit(127);
	}
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION && !PS5WL_VIDEOOUT_ONLY
	/* Probe after the native GPU and VideoOut are ready, but before any core
	 * attach/donation/BOOT. A stock guest must not fall back to llvmpipe. */
	if (ps5wl_session_virgl_enabled()) {
		int virgl_rc = gpu_result ? gpu_result : ps5wl_gpud_require_virgl();
		if (virgl_rc) {
			ps5log("fatal: hardware GL preflight failed rc=%d; refusing guest BOOT", virgl_rc);
			exit_status = 1;
			goto native_virgl_refusal;
		}
		ps5log("hardware GL preflight passed; RAMMAP self-test and HALT quiesce run after donation, before guest BOOT");
	}
#endif
	/* The session thread (session_thread.h) owns the guest session (compositor, gpud and PulseAudio are up, so the guest's devices can connect), Quit, the
	 * signals and the exit; it keeps working while this thread is inside a GPU call.  No session ops configured = a plain compositor, which it still ends. */
	const struct ps5wl_session_ops *session_ops = ps5wl_session_ops_default();
	const struct ps5wl_session_config session_config = { .result = &session_result };
	const struct ps5wl_st_ops st_ops = {
		.data = &server,
#ifdef PS5WL_PS5
		.thread_init = st_thread_init,
		.gpu_last_resort = st_gpu_last_resort,
#if defined(PS5WL_SESSION) && PS5WL_SESSION
		.session_closing = st_session_closing,
		.start_job_join = st_start_job_join,
#endif
#endif
		.session_closed = st_session_closed,
		.stop_services = st_stop_services,
		.signal_received = st_signal_received,
		.gpu_queue_lost = st_gpu_queue_lost,
		.exit_process = st_exit_process,
#ifndef PS5WL_PS5
		.wlroots_ack_ms = getenv("PS5WL_TEST_WLROOTS_ACK_MS") != NULL ? (unsigned)strtoul(getenv("PS5WL_TEST_WLROOTS_ACK_MS"), NULL, 10) : ST_WLROOTS_ACK_MS,
		.quit_hangs = getenv("PS5WL_TEST_QUIT_HANGS") != NULL,
#else
		.wlroots_ack_ms = ST_WLROOTS_ACK_MS,
#endif
		.gpu_shutdown_ms = (unsigned)server_gpu_dead_stage_ms(GPU_DEAD_SHUTDOWN_MS),
		.gpu_force_ms = (unsigned)server_gpu_dead_stage_ms(GPU_DEAD_FORCE_MS),
	};
	server.st = ps5wl_st_create(&st_ops, session_ops, &session_config);
	if (server.st == NULL && session_ops != NULL) {
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
		wlr_log(WLR_ERROR, "guest session unavailable; failing closed (no plain-compositor fallback)");
		wl_display_terminate(server.wl_display);
#else
		wlr_log(WLR_ERROR, "guest session unavailable; running as a plain compositor");
		server.st = ps5wl_st_create(&st_ops, NULL, NULL);
#endif
	}
	if (server.st != NULL) {
		if (ps5wl_st_has_session(server.st))
			server.session = server.st;
#if !(defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION)
		if (server.session != NULL) {
			if (ps5wl_st_start_session_sync(server.st) < 0) {
				wlr_log(WLR_ERROR, "guest session did not start; running as a plain compositor");
				server.session = NULL;
			} else {
				server.pad_input_booted = true;   /* the host session fixture is up as soon as start returns */
			}
		}
#endif
		if (wl_event_loop_add_fd(loop, ps5wl_st_event_fd(server.st), WL_EVENT_READABLE, session_thread_events, &server) == NULL ||
				ps5wl_st_run(server.st) != 0) {
			wlr_log(WLR_ERROR, "session thread unavailable; leaving the compositor");
			wl_display_terminate(server.wl_display);
		}
	}
#ifndef PS5WL_PS5
	if (getenv("PS5WL_TEST_MAIN_STALL_MS") != NULL) {
		struct wl_event_source *stall = wl_event_loop_add_timer(loop, test_main_stall,
			(void *)(uintptr_t)strtoul(getenv("PS5WL_TEST_MAIN_STALL_MS"), NULL, 10));
		if (stall != NULL)
			wl_event_source_timer_update(stall, 1000);
	}
#endif

	/* Run the Wayland event loop. This does not return until you exit the
	 * compositor. Starting the backend rigged up all of the necessary event
	 * loop configuration to listen to libinput events, DRM events, generate
	 * frame events at the refresh rate, and so on. */
	wlr_log(WLR_INFO, "Running Wayland compositor on WAYLAND_DISPLAY=%s",
			socket);
#ifdef PS5WL_PS5
	ps5_ui_thread_priority("wayland-dispatch");
	ps5log("wl_display_run begin");
	struct ps5_safety_marker eventloop_marker = ps5_safety_marker_enter("wl_display_dispatch");
#endif
#ifdef PS5WL_OWN_LOOP
	const enum ps5_loop_end loop_end = run_event_loop(server.wl_display);
	ps5log("event loop ended: %s", ps5_loop_end_name(loop_end));
#else
#if PS5WL_PF
	ps5wl_pf_epoll_register(wl_event_loop_get_fd(wl_display_get_event_loop(server.wl_display)));
#endif
	wl_display_run(server.wl_display);
#endif
#ifdef PS5WL_PS5
	ps5_safety_marker_leave(eventloop_marker);
#endif
#ifdef PS5WL_PS5
	ps5log("wl_display_run returned; guest/core teardown pending; wl_display_terminate calls seen=%u%s", atomic_load(&terminate_calls),
		atomic_load(&terminate_calls) ? "" : " (NONE: display->run was cleared without a wrapped terminate call)");
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION && !PS5WL_VIDEOOUT_ONLY
	goto native_virgl_continue;
native_virgl_refusal:
	/* The session was never created, attached, or BOOTed. Use the normal
	 * VideoOut/gpud teardown path, not an early process exit. */
	ps5log_flush_wait(1000);
native_virgl_continue:
#endif
#ifdef PS5WL_PS5
	ps5log("guest/core session teardown begin");
#endif
	/* The session thread closes the session: a Quit already did; a loop that ended by itself (validation deadline, dead loop) HALTs the guest here, after
	 * joining the BOOT worker. HALT is retained there until the core accepts it; nothing else is left for this thread to serve. */
	if (server.st != NULL)
		ps5wl_st_shutdown(server.st);
	write_session_result();
#ifdef PS5WL_PS5
	ps5log("guest/core session teardown end");
#endif
	server.session = NULL;
#ifdef PS5WL_PS5
	/* The core is stopped and dispatch is over. Do not destroy client imports,
	 * scene buffers or VideoOut mappings while a queued native render may
	 * still use them. Leave them to the BigApp lifecycle on a failed drain. */
	if (!ps5_renderer_drain(server.renderer)) {
		ps5log("wlroots Vulkan drain refused: retaining live GPU/VideoOut resources until native exit");
		ps5log_flush_wait(250);
		ps5_process_exit(1);
	}
	ps5_backend_set_render(server.backend, NULL, NULL, NULL);
#endif
	ps5wl_quit_prompt_destroy(server.quit_prompt);
	server.quit_prompt = NULL;


	/* Once wl_display_run returns, we destroy all clients then shut down the
	 * server. */
#ifdef PS5WL_PS5
	ps5log("Wayland clients teardown begin");
#endif
	wl_display_destroy_clients(server.wl_display);
#if defined(PS5WL_PS5) && !PS5WL_VIDEOOUT_ONLY
	ps5_dmabuf_ready_destroy(dmabuf_relay);      /* every parked commit's cancel_ready ran with its surface */
	dmabuf_relay = NULL;
#endif
#ifdef PS5WL_PS5
	ps5log("Wayland clients teardown end");
#endif
#ifdef PS5WL_PS5
	ps5_zc_scanout_destroy(server.zc_scanout);
	server.zc_scanout = NULL;
#endif

	wl_list_remove(&server.new_xdg_toplevel.link);
	wl_list_remove(&server.new_xdg_popup.link);

	wl_list_remove(&server.cursor_motion.link);
	wl_list_remove(&server.cursor_motion_absolute.link);
	wl_list_remove(&server.cursor_button.link);
	wl_list_remove(&server.cursor_axis.link);
	wl_list_remove(&server.cursor_frame.link);

	wl_list_remove(&server.new_input.link);
	wl_list_remove(&server.request_cursor.link);
	wl_list_remove(&server.keyboard_focus_change.link);
	wl_list_remove(&server.pointer_focus_change.link);
	wl_list_remove(&server.new_constraint.link);
	if (server.active_constraint != NULL) {
		wl_list_remove(&server.constraint_destroy.link);
	}
	wl_list_remove(&server.request_set_selection.link);
#ifndef PS5WL_PS5
	wl_list_remove(&server.virtual_keyboard.link);
	wl_list_remove(&server.virtual_pointer.link);
#elif defined(PS5WL_SESSION) && PS5WL_SESSION
	while (!wl_list_empty(&server.guest_cursor_devices)) {
		struct guest_cursor_device *device = wl_container_of(
			server.guest_cursor_devices.next, device, link);
		guest_cursor_device_destroy(&device->destroy, NULL);
	}
	wl_list_remove(&server.guest_cursor_virtual_pointer.link);
#endif

	wl_list_remove(&server.new_output.link);
#if defined(PS5WL_PS5) && PS5WL_TEST_SECONDS > 0
	wl_event_source_remove(test_timeout);
#endif

#ifdef PS5WL_PS5
	ps5log("wlroots renderer/allocator teardown begin");
#endif
	wlr_scene_node_destroy(&server.scene->tree.node);
	wlr_xcursor_manager_destroy(server.cursor_mgr);
	wlr_cursor_destroy(server.cursor);
	wl_list_remove(&server.renderer_lost.link);
	wl_event_source_remove(server.renderer_recover_timer);
	wlr_allocator_destroy(server.allocator);
	wlr_renderer_destroy(server.renderer);
	/* Audio and gpud stop on the session thread, after the wlroots objects that may use them are gone. */
	if (server.st != NULL)
		ps5wl_st_stop_services(server.st);
#if defined(PS5WL_PS5) && !PS5WL_VIDEOOUT_ONLY
	else
		stop_gpu_daemon();
#endif
#ifdef PS5WL_PS5
	ps5_renderer_finish();
#endif
#ifdef PS5WL_PS5
	ps5log("wlroots renderer/allocator teardown end; VideoOut backend teardown begin");
#endif
	destroy_backend(server.backend);
#ifdef PS5WL_PS5
	ps5log("VideoOut backend teardown end; wl_display_destroy begin");
#endif
	wl_display_destroy(server.wl_display);
#ifdef PS5WL_PS5
	ps5log("wl_display_destroy end");
#endif
	ps5wl_st_destroy(server.st);
#ifdef PS5WL_PS5
	ps5log("compositor clean shutdown");
	ps5log_flush_wait(1000);
	ps5_process_exit(exit_status);
#endif
	return exit_status;
}

int main(int argc, char *argv[]) {
	/* Block before the TCP logger starts a thread: a process
	 * signal must reach Wayland's signalfd, not an unmasked worker. */
	sigset_t quit_signals;
	sigemptyset(&quit_signals);
	sigaddset(&quit_signals, SIGINT);
	sigaddset(&quit_signals, SIGTERM);
	sigaddset(&quit_signals, SIGUSR1);
	int mask_rc = pthread_sigmask(SIG_BLOCK, &quit_signals, NULL);
	if (mask_rc) {
#ifdef PS5WL_PS5
		ps5log("cannot block quit signals: %s", strerror(mask_rc));
#else
		fprintf(stderr, "cannot block quit signals: %s\n", strerror(mask_rc));
#endif
		return 1;
	}
#ifdef PS5WL_PS5
#if defined(PS5WL_SESSION) && PS5WL_SESSION
	ps5wl_kernel_copy_sync_enable();
#endif
	ps5_safety_identify();
#endif
	int status = compositor_main(argc, argv);
	write_session_result();
#ifdef PS5WL_PS5
#if !PS5WL_VIDEOOUT_ONLY
	stop_gpu_daemon();
#endif
	/* BigApps require SDL's SystemServiceLoadExec("exit") lifecycle request. */
	ps5log_flush_wait(1000);
	ps5_process_exit(status);
#else
	return status;
#endif
}
