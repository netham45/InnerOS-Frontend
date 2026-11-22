/*
 * Client for the globals nested gamescope's Wayland backend needs:
 * wp_presentation, zwp_relative_pointer_manager_v1 and
 * zwp_pointer_constraints_v1 (plus wl_compositor/xdg_wm_base/wl_shm/wl_seat).
 * Host tests drive pointer events with virtual pointer; PS5 intentionally does
 * not expose input-injection globals, so its console row checks advertisement,
 * object requests and presentation only, never claims pointer-motion coverage.
 * Prints "OK <what>" / "FAIL <what>" lines; exit status counts FAIL lines.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "xdg-shell-client-protocol.h"
#include "presentation-time-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"
#include "pointer-constraints-unstable-v1-client-protocol.h"
#ifndef PS5WL_PS5
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"
#endif
#ifdef PS5WL_PS5
#include "../../common/ps5wl-client/ps5wl-client.h"
#include "../../common/ps5log/ps5log.h"
#define printf(...) ps5log(__VA_ARGS__)
#define puts(message) ps5log("%s", message)
#define DISPLAY_WIDTH 1920
#define DISPLAY_HEIGHT 1080
#else
#define DISPLAY_WIDTH 1280
#define DISPLAY_HEIGHT 720
#endif

#define W 640
#define H 360

static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct xdg_wm_base *wm_base;
static struct wl_seat *seat;
static struct wp_presentation *presentation;
static struct zwp_relative_pointer_manager_v1 *rel_mgr;
static struct zwp_pointer_constraints_v1 *constraints;
#ifndef PS5WL_PS5
static struct zwlr_virtual_pointer_manager_v1 *vp_mgr;
#endif
static struct wl_pointer *pointer;
static struct wl_display *display;

static int failures;
static int configured, fullscreen_configured, presented_ev, discarded_ev;
#ifndef PS5WL_PS5
static int entered, locked_ev, unlocked_ev, confined_ev, motion_count, rel_count;
static double rel_dx, rel_dy, last_sx, last_sy;
#endif

static void check(int ok, const char *what) { printf("%s %s\n", ok ? "OK" : "FAIL", what); if (!ok) failures++; }

static void reg(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t v) {
	(void)d;
	if (!strcmp(iface, "wl_compositor")) compositor = wl_registry_bind(r, name, &wl_compositor_interface, v < 4 ? v : 4);
	else if (!strcmp(iface, "wl_shm")) shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	else if (!strcmp(iface, "xdg_wm_base")) wm_base = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
	else if (!strcmp(iface, "wl_seat")) seat = wl_registry_bind(r, name, &wl_seat_interface, v < 5 ? v : 5);
	else if (!strcmp(iface, "wp_presentation")) presentation = wl_registry_bind(r, name, &wp_presentation_interface, 1);
	else if (!strcmp(iface, "zwp_relative_pointer_manager_v1")) rel_mgr = wl_registry_bind(r, name, &zwp_relative_pointer_manager_v1_interface, 1);
	else if (!strcmp(iface, "zwp_pointer_constraints_v1")) constraints = wl_registry_bind(r, name, &zwp_pointer_constraints_v1_interface, 1);
#ifndef PS5WL_PS5
	else if (!strcmp(iface, "zwlr_virtual_pointer_manager_v1")) vp_mgr = wl_registry_bind(r, name, &zwlr_virtual_pointer_manager_v1_interface, 1);
#endif
}
static void reg_rm(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }

static void wm_ping(void *d, struct xdg_wm_base *b, uint32_t s) { (void)d; xdg_wm_base_pong(b, s); }
static const struct xdg_wm_base_listener wm_listener = { wm_ping };
static void xs_configure(void *d, struct xdg_surface *s, uint32_t serial) { (void)d; xdg_surface_ack_configure(s, serial); configured = 1; }
static const struct xdg_surface_listener xs_listener = { xs_configure };
static void tl_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states) {
	(void)d; (void)t; (void)w; (void)h;
	uint32_t *state;
	wl_array_for_each(state, states) {
		if (*state == XDG_TOPLEVEL_STATE_FULLSCREEN) fullscreen_configured = 1;
	}
}
static void tl_close(void *d, struct xdg_toplevel *t) { (void)d; (void)t; }
static const struct xdg_toplevel_listener tl_listener = { tl_configure, tl_close, NULL, NULL };

#ifndef PS5WL_PS5
static void p_enter(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y) { (void)d; (void)p; (void)s; (void)sf; entered = 1; last_sx = wl_fixed_to_double(x); last_sy = wl_fixed_to_double(y); }
static void p_leave(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf) { (void)d; (void)p; (void)s; (void)sf; entered = 0; }
static void p_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) { (void)d; (void)p; (void)t; motion_count++; last_sx = wl_fixed_to_double(x); last_sy = wl_fixed_to_double(y); }
static void p_button(void *d, struct wl_pointer *p, uint32_t a, uint32_t b, uint32_t c, uint32_t e) { (void)d; (void)p; (void)a; (void)b; (void)c; (void)e; }
static void p_axis(void *d, struct wl_pointer *p, uint32_t a, uint32_t b, wl_fixed_t c) { (void)d; (void)p; (void)a; (void)b; (void)c; }
static void p_frame(void *d, struct wl_pointer *p) { (void)d; (void)p; }
static const struct wl_pointer_listener p_listener = { p_enter, p_leave, p_motion, p_button, p_axis, p_frame, NULL, NULL, NULL };

static void rel_motion(void *d, struct zwp_relative_pointer_v1 *r, uint32_t hi, uint32_t lo, wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t ux, wl_fixed_t uy) {
	(void)d; (void)r; (void)hi; (void)lo; (void)ux; (void)uy;
	rel_count++; rel_dx += wl_fixed_to_double(dx); rel_dy += wl_fixed_to_double(dy);
}
static const struct zwp_relative_pointer_v1_listener rel_listener = { rel_motion };

static void lk_locked(void *d, struct zwp_locked_pointer_v1 *l) { (void)d; (void)l; locked_ev = 1; }
static void lk_unlocked(void *d, struct zwp_locked_pointer_v1 *l) { (void)d; (void)l; unlocked_ev = 1; }
static const struct zwp_locked_pointer_v1_listener lk_listener = { lk_locked, lk_unlocked };
static void cf_confined(void *d, struct zwp_confined_pointer_v1 *c) { (void)d; (void)c; confined_ev = 1; }
static void cf_unconfined(void *d, struct zwp_confined_pointer_v1 *c) { (void)d; (void)c; confined_ev = 0; }
static const struct zwp_confined_pointer_v1_listener cf_listener = { cf_confined, cf_unconfined };
#endif

static void fb_sync(void *d, struct wp_presentation_feedback *f, struct wl_output *o) { (void)d; (void)f; (void)o; }
static void fb_presented(void *d, struct wp_presentation_feedback *f, uint32_t a, uint32_t b, uint32_t c, uint32_t r, uint32_t sh, uint32_t sl, uint32_t fl) {
	(void)d; (void)f; (void)a; (void)b; (void)c; (void)r; (void)sh; (void)sl; (void)fl; presented_ev = 1;
}
static void fb_discarded(void *d, struct wp_presentation_feedback *f) { (void)d; (void)f; discarded_ev = 1; }
static const struct wp_presentation_feedback_listener fb_listener = { fb_sync, fb_presented, fb_discarded };

static void pump_poll(int ms) {
	struct timespec t0, now;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	do {
		struct pollfd pfd = { wl_display_get_fd(display), POLLIN, 0 };

		while (wl_display_prepare_read(display) != 0) wl_display_dispatch_pending(display);
		wl_display_flush(display);
		if (poll(&pfd, 1, 20) > 0) wl_display_read_events(display); else wl_display_cancel_read(display);
		wl_display_dispatch_pending(display);
		clock_gettime(CLOCK_MONOTONIC, &now);
	} while ((now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000 < ms);
}

#ifndef PS5WL_PS5
static void move(struct zwlr_virtual_pointer_v1 *vp, double dx, double dy) {
	zwlr_virtual_pointer_v1_motion(vp, 0, wl_fixed_from_double(dx), wl_fixed_from_double(dy));
	zwlr_virtual_pointer_v1_frame(vp);
	pump_poll(150);
}
#endif

int main(void) {
	struct wl_registry *registry;
	const struct wl_registry_listener rl = { reg, reg_rm };
	struct wl_surface *surface;
	struct xdg_surface *xs;
	struct xdg_toplevel *tl;
#ifndef PS5WL_PS5
	struct zwlr_virtual_pointer_v1 *vp;
#endif
	struct zwp_relative_pointer_v1 *rel;
	struct zwp_locked_pointer_v1 *lock;
	struct zwp_confined_pointer_v1 *conf;
	struct wl_region *region;
	struct wl_shm_pool *pool;
	struct wl_buffer *buffer;
	struct wp_presentation_feedback *fb;
	int fd;
	void *map;

#ifdef PS5WL_PS5
	if (ps5wl_client_init("ps5wl-gsp", 9682) < 0) return 1;
	display = ps5wl_client_connect(15000);
#else
	display = wl_display_connect(NULL);
#endif
	if (display == NULL) { puts("FAIL connect"); return 1; }
	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &rl, NULL);
	wl_display_roundtrip(display);
	/* gamescope's Init() refuses to start unless all of these are present */
	check(compositor && shm && wm_base && seat, "compositor/shm/xdg_wm_base/seat globals");
	check(presentation != NULL, "wp_presentation global");
	check(rel_mgr != NULL, "zwp_relative_pointer_manager_v1 global");
	check(constraints != NULL, "zwp_pointer_constraints_v1 global");
#ifdef PS5WL_PS5
	if (!compositor || !shm || !wm_base || !seat || !presentation || !rel_mgr || !constraints) {
		ps5log_flush_wait(1500);
		return 1;
	}
#else
	if (!compositor || !shm || !wm_base || !seat || !presentation || !rel_mgr || !constraints || !vp_mgr) return 1;
#endif
	xdg_wm_base_add_listener(wm_base, &wm_listener, NULL);

#ifndef PS5WL_PS5
	vp = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(vp_mgr, seat);
	wl_display_roundtrip(display);
#endif
	pointer = wl_seat_get_pointer(seat);
#ifndef PS5WL_PS5
	wl_pointer_add_listener(pointer, &p_listener, NULL);
#endif
	rel = zwp_relative_pointer_manager_v1_get_relative_pointer(rel_mgr, pointer);
#ifndef PS5WL_PS5
	zwp_relative_pointer_v1_add_listener(rel, &rel_listener, NULL);
#endif

	surface = wl_compositor_create_surface(compositor);
	xs = xdg_wm_base_get_xdg_surface(wm_base, surface);
	xdg_surface_add_listener(xs, &xs_listener, NULL);
	tl = xdg_surface_get_toplevel(xs);
	xdg_toplevel_add_listener(tl, &tl_listener, NULL);
	/* The in-kernel guest scanout presenter does this before its first empty
	 * commit. The compositor must defer configure until the xdg role exists. */
	xdg_toplevel_set_fullscreen(tl, NULL);
	wl_surface_commit(surface);
	wl_display_roundtrip(display);
	check(configured, "xdg toplevel configured");
	check(fullscreen_configured, "pre-initial-commit fullscreen configure");
#ifdef PS5WL_PS5
	fd = ps5wl_client_shm(W * H * 4);
#else
	fd = memfd_create("buf", 0);
#endif
	if (fd < 0 || ftruncate(fd, W * H * 4) != 0) { puts("FAIL memfd"); return 1; }
	map = mmap(NULL, W * H * 4, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	memset(map, 0x80, W * H * 4);
	pool = wl_shm_create_pool(shm, fd, W * H * 4);
	buffer = wl_shm_pool_create_buffer(pool, 0, W, H, W * 4, WL_SHM_FORMAT_XRGB8888);
	wl_surface_attach(surface, buffer, 0, 0);
	fb = wp_presentation_feedback(presentation, surface);
	wp_presentation_feedback_add_listener(fb, &fb_listener, NULL);
	wl_surface_damage(surface, 0, 0, W, H);
	wl_surface_commit(surface);
	pump_poll(1500);
	check(presented_ev || discarded_ev, "wp_presentation feedback answered (presented or discarded)");
	check(presented_ev, "wp_presentation feedback: presented");

#ifdef PS5WL_PS5
	/* No virtual pointer exists on the production PS5 backend.  Exercise
	 * relative/constraint object requests, not activation or pointer motion. */
	lock = zwp_pointer_constraints_v1_lock_pointer(constraints, surface, pointer, NULL, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
	check(wl_display_roundtrip(display) >= 0, "pointer lock request accepted");
	zwp_locked_pointer_v1_destroy(lock);
	check(wl_display_roundtrip(display) >= 0, "pointer unlock request accepted");
	region = wl_compositor_create_region(compositor);
	wl_region_add(region, 100, 100, 200, 200);
	conf = zwp_pointer_constraints_v1_confine_pointer(constraints, surface, pointer, region, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
	check(wl_display_roundtrip(display) >= 0, "pointer confine request accepted");
	zwp_confined_pointer_v1_destroy(conf);
	zwp_relative_pointer_v1_destroy(rel);
	check(wl_display_roundtrip(display) >= 0, "relative pointer request accepted");
	printf("RESULT failures=%d globals/presentation/objects; pointer motion not tested (physical input required)\n", failures);
	/* Keep the mapped surface present for an external VideoOut capture. */
	sleep(10);
	ps5log_flush_wait(1500);
#else
	/* put the pointer in the window: the virtual pointer is absolute-positioned, then everything else is relative */
	zwlr_virtual_pointer_v1_motion_absolute(vp, 0, 150, 120, DISPLAY_WIDTH, DISPLAY_HEIGHT);
	zwlr_virtual_pointer_v1_frame(vp);
	pump_poll(300);
	check(entered, "pointer entered the window");

	/* unconstrained: relative and absolute-surface motion both arrive */
	rel_count = 0; rel_dx = rel_dy = 0; motion_count = 0;
	move(vp, 10, 5);
	check(rel_count == 1 && fabs(rel_dx - 10) < 0.01 && fabs(rel_dy - 5) < 0.01, "relative motion (10,5) delivered");
	check(motion_count == 1 && fabs(last_sx - 160) < 1.5 && fabs(last_sy - 125) < 1.5, "wl_pointer.motion delivered and moved (160,125)");

	/* locked: relative motion keeps coming, the pointer does not move and wl_pointer.motion stops */
	lock = zwp_pointer_constraints_v1_lock_pointer(constraints, surface, pointer, NULL, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
	zwp_locked_pointer_v1_add_listener(lock, &lk_listener, NULL);
	pump_poll(300);
	check(locked_ev, "pointer lock activated (locked event)");
	rel_count = 0; rel_dx = rel_dy = 0; motion_count = 0;
	move(vp, 7, -3);
	move(vp, 7, -3);
	check(rel_count == 2 && fabs(rel_dx - 14) < 0.01 && fabs(rel_dy + 6) < 0.01, "locked: relative motion still delivered (14,-6)");
	check(motion_count == 0, "locked: no wl_pointer.motion");
	zwlr_virtual_pointer_v1_motion_absolute(vp, 0, 900, 600, DISPLAY_WIDTH, DISPLAY_HEIGHT);
	zwlr_virtual_pointer_v1_frame(vp);
	pump_poll(200);
	check(motion_count == 0, "locked: absolute motion ignored");
	zwp_locked_pointer_v1_destroy(lock);
	pump_poll(200);

	/* unlocked: motion resumes from where the pointer stayed (160,125) + the new delta */
	motion_count = 0;
	move(vp, 20, 20);
	check(motion_count >= 1 && fabs(last_sx - 180) < 1.5 && fabs(last_sy - 145) < 1.5, "unlocked: motion resumes from the locked position (180,145)");

	/* confined to the surface-local box [100,100]-[300,300]: pushing far right stops at the edge */
	region = wl_compositor_create_region(compositor);
	wl_region_add(region, 100, 100, 200, 200);
	conf = zwp_pointer_constraints_v1_confine_pointer(constraints, surface, pointer, region, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
	zwp_confined_pointer_v1_add_listener(conf, &cf_listener, NULL);
	pump_poll(300);
	check(confined_ev, "pointer confine activated (confined event)");
	rel_count = 0; motion_count = 0;
	for (int i = 0; i < 30; i++) move(vp, 40, 0);
	check(rel_count == 30, "confined: every relative motion delivered");
	check(last_sx < 300.0 && last_sx > 250.0, "confined: pointer stopped inside the region's right edge");
	zwp_confined_pointer_v1_destroy(conf);
	pump_poll(200);
	/* PS5 cursor regression: sustain pointer motion while the mapped client
	 * repeatedly damages/commits frames, without a client/scene lifetime race. */
	motion_count = 0;
	for (int i = 0; i < 1024; ++i) {
		zwlr_virtual_pointer_v1_motion_absolute(vp, 0, 150 + i % 200,
			120 + i % 130, DISPLAY_WIDTH, DISPLAY_HEIGHT);
		zwlr_virtual_pointer_v1_frame(vp);
		if (i % 32 == 31) {
			wl_surface_damage(surface, 0, 0, W, H);
			wl_surface_commit(surface);
			pump_poll(30);
		}
	}
	check(motion_count >= 1000, "rapid virtual-pointer motion delivered during 32 continuous frame commits");
	presented_ev = discarded_ev = 0;
	fb = wp_presentation_feedback(presentation, surface);
	wp_presentation_feedback_add_listener(fb, &fb_listener, NULL);
	wl_surface_damage(surface, 0, 0, W, H);
	wl_surface_commit(surface);
	pump_poll(700);
	check(presented_ev, "presentation callback survives sustained motion and continuous commits");

	printf("RESULT failures=%d\n", failures);
#endif
	wl_display_disconnect(display);
	return failures;
}
