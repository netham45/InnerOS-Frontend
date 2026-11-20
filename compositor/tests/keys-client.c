/*
 * Test client: types key sequences through zwp_virtual_keyboard_v1 so the compositor's key routing can be driven without a
 * real keyboard.  Usage: keys-client STEP...   with
 *   mods:N        set the depressed modifier mask (xkb: shift 1, ctrl 4, alt 8, logo 64)
 *   press:CODE    evdev key press      release:CODE   evdev key release      tap:CODE   press + release
 *   sleep:MS      wait (the compositor handles the events meanwhile)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "virtual-keyboard-unstable-v1-client-protocol.h"

static struct wl_seat *seat;
static struct zwp_virtual_keyboard_manager_v1 *manager;

static void global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
	(void)data;
	(void)version;
	if (strcmp(interface, "wl_seat") == 0) {
		seat = wl_registry_bind(registry, name, &wl_seat_interface, 1);
	} else if (strcmp(interface, "zwp_virtual_keyboard_manager_v1") == 0) {
		manager = wl_registry_bind(registry, name, &zwp_virtual_keyboard_manager_v1_interface, 1);
	}
}

static void global_remove(void *data, struct wl_registry *registry, uint32_t name) {
	(void)data;
	(void)registry;
	(void)name;
}

static uint32_t now_ms(void) {
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint32_t)((uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000);
}

int main(int argc, char **argv) {
	struct wl_display *display = wl_display_connect(NULL);
	struct wl_registry *registry;
	const struct wl_registry_listener listener = { global, global_remove };
	struct zwp_virtual_keyboard_v1 *keyboard;
	struct xkb_context *context;
	struct xkb_keymap *keymap;
	char *text;
	size_t size;
	int fd, i;

	if (display == NULL) {
		fprintf(stderr, "keys-client: no WAYLAND_DISPLAY\n");
		return 1;
	}
	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &listener, NULL);
	wl_display_roundtrip(display);
	if (seat == NULL || manager == NULL) {
		fprintf(stderr, "keys-client: compositor has no virtual keyboard manager\n");
		return 1;
	}
	context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	keymap = xkb_keymap_new_from_names(context, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
	if (keymap == NULL) {
		fprintf(stderr, "keys-client: cannot compile a keymap (XKB_CONFIG_ROOT?)\n");
		return 1;
	}
	text = xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
	size = strlen(text) + 1;
	fd = memfd_create("keymap", 0);
	if (fd < 0 || ftruncate(fd, (off_t)size) < 0 || write(fd, text, size) != (ssize_t)size) {
		perror("keys-client keymap");
		return 1;
	}
	keyboard = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(manager, seat);
	zwp_virtual_keyboard_v1_keymap(keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)size);
	wl_display_roundtrip(display);

	for (i = 1; i < argc; i++) {
		unsigned long v;

		if (sscanf(argv[i], "mods:%lu", &v) == 1) {
			zwp_virtual_keyboard_v1_modifiers(keyboard, (uint32_t)v, 0, 0, 0);
		} else if (sscanf(argv[i], "press:%lu", &v) == 1) {
			zwp_virtual_keyboard_v1_key(keyboard, now_ms(), (uint32_t)v, WL_KEYBOARD_KEY_STATE_PRESSED);
		} else if (sscanf(argv[i], "release:%lu", &v) == 1) {
			zwp_virtual_keyboard_v1_key(keyboard, now_ms(), (uint32_t)v, WL_KEYBOARD_KEY_STATE_RELEASED);
		} else if (sscanf(argv[i], "tap:%lu", &v) == 1) {
			zwp_virtual_keyboard_v1_key(keyboard, now_ms(), (uint32_t)v, WL_KEYBOARD_KEY_STATE_PRESSED);
			zwp_virtual_keyboard_v1_key(keyboard, now_ms(), (uint32_t)v, WL_KEYBOARD_KEY_STATE_RELEASED);
		} else if (sscanf(argv[i], "sleep:%lu", &v) == 1) {
			wl_display_roundtrip(display);
			usleep((useconds_t)v * 1000);
			continue;
		} else {
			fprintf(stderr, "keys-client: bad step %s\n", argv[i]);
			return 2;
		}
		wl_display_roundtrip(display);
	}
	wl_display_disconnect(display);
	return 0;
}
