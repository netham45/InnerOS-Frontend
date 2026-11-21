/* Pins the compositor key routing table (src/keyroute.c). */
#include <stdio.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "../src/keyroute.h"

static int failures;

static void expect(const char *name, uint32_t mods, uint32_t sym, uint32_t keycode, size_t toplevels, bool core,
		enum ps5wl_key_action want) {
	struct ps5wl_key_event e = { .mods = mods, .keysym = sym, .keycode = keycode, .toplevels = toplevels, .core_focused = core };
	enum ps5wl_key_action got = ps5wl_key_route(&e);

	if (got != want) {
		fprintf(stderr, "FAIL %s: got %d want %d\n", name, got, want);
		failures++;
	}
}

int main(void) {
	const uint32_t A = KR_MOD_ALT, C = KR_MOD_CTRL, L = KR_MOD_LOGO;

	/* Quit chords: always the compositor's, with or without the guest focused. */
	expect("alt+esc", A, XKB_KEY_Escape, 1, 1, false, PS5WL_KEY_QUIT_PROMPT);
	expect("alt+esc guest focused", A, XKB_KEY_Escape, 1, 1, true, PS5WL_KEY_QUIT_PROMPT);
	expect("logo+esc", L, XKB_KEY_Escape, 1, 1, false, PS5WL_KEY_QUIT_PROMPT);
	expect("ctrl+alt+backspace", C | A, XKB_KEY_BackSpace, KR_KEYCODE_BACKSPACE, 1, false, PS5WL_KEY_QUIT_PROMPT);
	expect("ctrl+alt+backspace guest focused", C | A, XKB_KEY_BackSpace, KR_KEYCODE_BACKSPACE, 3, true, PS5WL_KEY_QUIT_PROMPT);
	expect("plain escape", 0, XKB_KEY_Escape, 1, 1, false, PS5WL_KEY_PASS);
	expect("ctrl+esc", C, XKB_KEY_Escape, 1, 1, false, PS5WL_KEY_PASS);
	expect("alt+backspace", A, XKB_KEY_BackSpace, KR_KEYCODE_BACKSPACE, 1, false, PS5WL_KEY_PASS);
	expect("ctrl+backspace", C, XKB_KEY_BackSpace, KR_KEYCODE_BACKSPACE, 1, false, PS5WL_KEY_PASS);

	/* Alt+F1/Alt+Tab: the compositor's only to cycle between toplevels, never when the guest has focus. */
	expect("alt+tab 2 toplevels", A, XKB_KEY_Tab, 15, 2, false, PS5WL_KEY_CYCLE_FOCUS);
	expect("alt+f1 2 toplevels", A, XKB_KEY_F1, 59, 2, false, PS5WL_KEY_CYCLE_FOCUS);
	expect("alt+tab 1 toplevel (nothing to cycle: client's)", A, XKB_KEY_Tab, 15, 1, false, PS5WL_KEY_PASS);
	expect("alt+f1 0 toplevels", A, XKB_KEY_F1, 59, 0, false, PS5WL_KEY_PASS);
	expect("alt+tab guest focused", A, XKB_KEY_Tab, 15, 2, true, PS5WL_KEY_PASS);
	expect("alt+f1 guest focused (Linux VT switch)", A, XKB_KEY_F1, 59, 3, true, PS5WL_KEY_PASS);
	expect("ctrl+alt+f1 guest focused", C | A, XKB_KEY_F1, 59, 3, true, PS5WL_KEY_PASS);
	expect("ctrl+alt+f2 guest focused", C | A, XKB_KEY_F2, 60, 3, true, PS5WL_KEY_PASS);
	expect("alt+f2 guest focused", A, XKB_KEY_F2, 60, 2, true, PS5WL_KEY_PASS);
	expect("alt+sysrq guest focused", A, XKB_KEY_Sys_Req, 99, 2, true, PS5WL_KEY_PASS);

	/* Physical Logo+Tab remains a compositor focus switch; DualSense Options
	 * is BTN_START on the guest gamepad and never synthesizes keyboard keys. */
	expect("logo+tab 2 toplevels guest focused", L, XKB_KEY_Tab, 15, 2, true, PS5WL_KEY_CYCLE_FOCUS);
	expect("logo+tab 1 toplevel", L, XKB_KEY_Tab, 15, 1, true, PS5WL_KEY_PASS);

	/* Everything else is the client's. */
	expect("plain tab", 0, XKB_KEY_Tab, 15, 3, false, PS5WL_KEY_PASS);
	expect("alt+x", A, XKB_KEY_x, 45, 3, false, PS5WL_KEY_PASS);
	expect("alt+x guest focused", A, XKB_KEY_x, 45, 3, true, PS5WL_KEY_PASS);

	if (failures) {
		fprintf(stderr, "%d failures\n", failures);
		return 1;
	}
	puts("keyroute: all cases passed");
	return 0;
}
