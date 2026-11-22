#include "../src/guest_pointer.h"

#include <assert.h>

int main(void) {
	struct ps5wl_guest_pointer input = {0};
	const double initial_x = 960, initial_y = 540;

	/* Native deltas have no effect until the guest's input position is seeded. */
	ps5wl_guest_pointer_move(&input, 100, 20, 0, 0, 1920, 1080);
	assert(!input.initialized);
	ps5wl_guest_pointer_set(&input, initial_x, initial_y, 0, 0, 1920, 1080);
	ps5wl_guest_pointer_move(&input, 100, 20, 0, 0, 1920, 1080);
	assert(input.x == 1060 && input.y == 560);

	/* A delayed guest MOVE_CURSOR may update the visible cursor after newer
	 * USB samples. Its visual feedback must not rebase the native input state. */
	struct ps5wl_guest_pointer visible = {0};
	ps5wl_guest_pointer_set(&visible, initial_x, initial_y, 0, 0, 1920, 1080);
	ps5wl_guest_pointer_move(&input, 10, -25, 0, 0, 1920, 1080);
	ps5wl_guest_pointer_set(&visible, 1060, 560, 0, 0, 1920, 1080);
	assert(visible.x == 1060 && visible.y == 560);
	assert(input.x == 1070 && input.y == 535);
	ps5wl_guest_pointer_move(&input, 15, 30, 0, 0, 1920, 1080);
	assert(input.x == 1085 && input.y == 565);
	ps5wl_guest_pointer_move(&input, 2000, -2000, 0, 0, 1920, 1080);
	assert(input.x == 1919 && input.y == 0);

	/* A resize changes bounds, but an invalid output does not forge motion. */
	ps5wl_guest_pointer_set(&input, 1950, 1200, 10, 20, 1280, 720);
	assert(input.x == 1289 && input.y == 739);
	ps5wl_guest_pointer_move(&input, -1500, -800, 10, 20, 1280, 720);
	assert(input.x == 10 && input.y == 20);
	ps5wl_guest_pointer_move(&input, 300, 300, 0, 0, 0, 0);
	assert(input.x == 10 && input.y == 20);
	return 0;
}
