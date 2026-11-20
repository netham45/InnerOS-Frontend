#include "keyroute.h"

#include <xkbcommon/xkbcommon-keysyms.h>

enum ps5wl_key_action ps5wl_key_route(const struct ps5wl_key_event *event) {
	const bool alt = (event->mods & KR_MOD_ALT) != 0;
	const bool logo = (event->mods & KR_MOD_LOGO) != 0;
	const bool ctrl = (event->mods & KR_MOD_CTRL) != 0;

	/* Quit combinations: always the compositor's, even while the guest has focus. */
	if (ctrl && alt && event->keycode == KR_KEYCODE_BACKSPACE) {
		return PS5WL_KEY_QUIT_PROMPT;
	}
	if ((alt || logo) && event->keysym == XKB_KEY_Escape) {
		return PS5WL_KEY_QUIT_PROMPT;
	}

	if (event->keysym == XKB_KEY_F1 || event->keysym == XKB_KEY_Tab) {
		/* Logo+Tab is what the DualSense Options key sends; it is the only focus switch a pad has, so it stays the
		 * compositor's.  Alt+F1/Alt+Tab belong to the guest (Linux VT switching, window managers) while its surface has
		 * focus. */
		const bool compositor_combo = logo || (alt && !event->core_focused);
		if (compositor_combo && event->toplevels >= 2) {
			return PS5WL_KEY_CYCLE_FOCUS;
		}
	}
	return PS5WL_KEY_PASS;      /* with fewer than two toplevels there is nothing to cycle: the key is the client's */
}
