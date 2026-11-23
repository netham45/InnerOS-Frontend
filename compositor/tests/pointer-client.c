/*
 * Test client: drives the compositor's pointer through zwlr_virtual_pointer_v1 (the same wlr_cursor path as a mouse).
 * Usage: pointer-client STEP...   with
 *   motion:DX,DY    relative motion        abs:X,Y   absolute position, X and Y in 0..1000 of the output
 *   button:CODE:S   evdev button CODE, S = 1 press / 0 release        sleep:MS
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"

static struct zwlr_virtual_pointer_manager_v1 *manager;
static struct wl_seat *seat;

static void global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t v) {
	(void)d; (void)v;
	if (!strcmp(iface, "wl_seat"))
		seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
	else if (!strcmp(iface, "zwlr_virtual_pointer_manager_v1"))
		manager = wl_registry_bind(r, name, &zwlr_virtual_pointer_manager_v1_interface, 1);
}
static void global_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener listener = { .global = global, .global_remove = global_remove };

static uint32_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

int main(int argc, char **argv) {
	struct wl_display *display = wl_display_connect(NULL);
	if (!display) return 1;
	struct wl_registry *registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &listener, NULL);
	wl_display_roundtrip(display);
	if (!manager) { fprintf(stderr, "no virtual pointer manager\n"); return 1; }
	struct zwlr_virtual_pointer_v1 *vp = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(manager, seat);
	for (int i = 1; i < argc; i++) {
		double a, b;
		unsigned code, state;
		int ms;
		if (sscanf(argv[i], "motion:%lf,%lf", &a, &b) == 2) {
			zwlr_virtual_pointer_v1_motion(vp, now_ms(), wl_fixed_from_double(a), wl_fixed_from_double(b));
			zwlr_virtual_pointer_v1_frame(vp);
		} else if (sscanf(argv[i], "abs:%lf,%lf", &a, &b) == 2) {
			zwlr_virtual_pointer_v1_motion_absolute(vp, now_ms(), (uint32_t)a, (uint32_t)b, 1000, 1000);
			zwlr_virtual_pointer_v1_frame(vp);
		} else if (sscanf(argv[i], "button:%u:%u", &code, &state) == 2) {
			zwlr_virtual_pointer_v1_button(vp, now_ms(), code, state ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
			zwlr_virtual_pointer_v1_frame(vp);
		} else if (sscanf(argv[i], "sleep:%d", &ms) == 1) {
			wl_display_roundtrip(display);
			usleep((useconds_t)ms * 1000);
			continue;
		} else {
			fprintf(stderr, "bad step %s\n", argv[i]);
			return 2;
		}
		wl_display_roundtrip(display);
	}
	zwlr_virtual_pointer_v1_destroy(vp);
	wl_display_roundtrip(display);
	return 0;
}
