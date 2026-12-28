/* Quit prompt: answer keys and the built-in text renderer (src/quitprompt.c). */
#include <stdio.h>
#include <stdlib.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "../src/quitprompt.h"

static int failures;

#define CHECK(cond, what) do { if (!(cond)) { fprintf(stderr, "FAIL %s (line %d)\n", what, __LINE__); failures++; } } while (0)

int main(void) {
	const char *lines1[] = { "H" };
	const char *lines2[] = { "I", "" , "?" };
	int w, h;
	uint32_t *px;

	CHECK(ps5wl_prompt_key(XKB_KEY_Return) == PS5WL_PROMPT_CONFIRM, "Return confirms");
	CHECK(ps5wl_prompt_key(XKB_KEY_KP_Enter) == PS5WL_PROMPT_CONFIRM, "KP_Enter confirms");
	CHECK(ps5wl_prompt_key(XKB_KEY_y) == PS5WL_PROMPT_CONFIRM, "y confirms");
	CHECK(ps5wl_prompt_key(XKB_KEY_Y) == PS5WL_PROMPT_CONFIRM, "Y confirms");
	CHECK(ps5wl_prompt_key(XKB_KEY_f) == PS5WL_PROMPT_FORCE, "f forces off");
	CHECK(ps5wl_prompt_key(XKB_KEY_F) == PS5WL_PROMPT_FORCE, "F forces off");
	CHECK(ps5wl_prompt_key(XKB_KEY_m) == PS5WL_PROMPT_MANAGER, "m opens the manager");
	CHECK(ps5wl_prompt_key(XKB_KEY_M) == PS5WL_PROMPT_MANAGER, "M opens the manager");
	CHECK(ps5wl_prompt_key(XKB_KEY_Escape) == PS5WL_PROMPT_CANCEL, "Escape cancels");
	CHECK(ps5wl_prompt_key(XKB_KEY_n) == PS5WL_PROMPT_CANCEL, "n cancels");
	CHECK(ps5wl_prompt_key(XKB_KEY_N) == PS5WL_PROMPT_CANCEL, "N cancels");
	CHECK(ps5wl_prompt_key(XKB_KEY_BackSpace) == PS5WL_PROMPT_CANCEL, "BackSpace cancels");
	CHECK(ps5wl_prompt_key(XKB_KEY_space) == PS5WL_PROMPT_NONE, "space does nothing");
	CHECK(ps5wl_prompt_key(XKB_KEY_Tab) == PS5WL_PROMPT_NONE, "Tab does nothing");
	CHECK(ps5wl_prompt_key(XKB_KEY_a) == PS5WL_PROMPT_NONE, "a does nothing");

	/* One 'H', scale 2: width = 1 cell (6*2) + 2*5*2 padding; height = 7*2 + 2*5*2 (no trailing leading). */
	px = ps5wl_prompt_render(lines1, 1, 2, &w, &h);
	CHECK(px != NULL, "render H");
	if (px != NULL) {
		CHECK(w == 12 + 20, "H width");
		CHECK(h == 14 + 20, "H height");
		CHECK(px[0] == 0xFFFFFFFFu, "corner is border");
		CHECK(px[(h / 2) * w + w / 2] != 0, "centre is opaque");
		/* H: columns 0 and 4 set on every row, column 1 only on row 3.  Glyph origin: x0 = (w - (6*2 - 2)) / 2, y0 = 10. */
		{
			int x0 = (w - 10) / 2, y0 = 10;

			CHECK(px[y0 * w + x0] == 0xFFFFFFFFu, "H left stem top");
			CHECK(px[y0 * w + x0 + 8] == 0xFFFFFFFFu, "H right stem top (col 4, scale 2)");
			CHECK(px[y0 * w + x0 + 4] != 0xFFFFFFFFu, "H gap top");
			CHECK(px[(y0 + 6) * w + x0 + 4] == 0xFFFFFFFFu, "H crossbar (row 3, scale 2)");
		}
		free(px);
	}
	px = ps5wl_prompt_render(lines2, 3, 3, &w, &h);
	CHECK(px != NULL, "render three lines");
	CHECK(h == 3 * (21 + 9) + 30 - 9, "three-line height");
	free(px);
	CHECK(ps5wl_prompt_render(lines1, 0, 2, &w, &h) == NULL, "zero lines");
	CHECK(ps5wl_prompt_render(lines1, 1, 0, &w, &h) == NULL, "zero scale");

	if (failures) {
		fprintf(stderr, "%d failures\n", failures);
		return 1;
	}
	puts("quitprompt: all checks passed");
	return 0;
}
