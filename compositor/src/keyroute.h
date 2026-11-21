/*
 * Compositor key routing: which key presses are the compositor's and which belong to the focused client.
 * Pure (no wlroots, no I/O) so a host unit test can pin the whole table (tests/keyroute.c).
 *
 * Under the session lifetime ruling (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 6.2/6.3) the Linux guest dies with this process,
 * so the combinations that used to terminate the compositor now ask the session to Quit, after an "Are you sure?" prompt.
 */
#ifndef PS5WL_KEYROUTE_H
#define PS5WL_KEYROUTE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define KR_MOD_CTRL 1u
#define KR_MOD_ALT  2u
#define KR_MOD_LOGO 4u

#define KR_KEYCODE_BACKSPACE 14u        /* evdev KEY_BACKSPACE */

enum ps5wl_key_action {
	PS5WL_KEY_PASS,         /* deliver to the focused client */
	PS5WL_KEY_CYCLE_FOCUS,  /* compositor: focus the next toplevel (swallowed) */
	PS5WL_KEY_QUIT_PROMPT,  /* compositor: show the Quit confirmation (swallowed) */
};

struct ps5wl_key_event {
	uint32_t mods;          /* KR_MOD_* held when the key went down */
	uint32_t keysym;        /* xkb keysym of the key (XKB_KEY_*) */
	uint32_t keycode;       /* evdev keycode (without the +8 xkb offset) */
	size_t toplevels;       /* mapped toplevels the compositor could cycle between */
	bool core_focused;      /* the focused toplevel is the Linux guest's display surface */
};

/* Called for presses only; paired release filtering belongs to the compositor. */
enum ps5wl_key_action ps5wl_key_route(const struct ps5wl_key_event *event);

#endif
