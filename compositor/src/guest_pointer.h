#ifndef PS5WL_GUEST_POINTER_H
#define PS5WL_GUEST_POINTER_H

#include <stdbool.h>

/* Logical pointer position used only to deliver native input to the guest.
 * The visible cursor follows the guest's virtio-gpu MOVE_CURSOR instead. */
struct ps5wl_guest_pointer {
	double x, y;
	bool initialized;
};

void ps5wl_guest_pointer_set(struct ps5wl_guest_pointer *pointer,
		double x, double y, int left, int top, int width, int height);
void ps5wl_guest_pointer_move(struct ps5wl_guest_pointer *pointer,
		double dx, double dy, int left, int top, int width, int height);

/* The native pointer routed into the guest (compositor server_cursor_motion /
 * server_cursor_motion_absolute while the guest owns the pointer), kept pure
 * so host tests drive exactly the production arithmetic:
 *  - `output` is the output layout box, `toplevel_left/top` the guest
 *    toplevel's origin in layout coordinates;
 *  - the pointer is seeded once from the visible cursor (seed_x/y) and then
 *    ONLY native samples move it: the guest's own MOVE_CURSOR feedback
 *    (visible cursor, virtual pointer) never rebases it;
 *  - the result is the position in the guest surface's own coordinates, what
 *    wl_pointer.motion carries (the core scales it to the guest tablet). */
struct ps5wl_guest_box { int x, y, width, height; };
bool ps5wl_guest_pointer_route_motion(struct ps5wl_guest_pointer *pointer,
		double dx, double dy, double seed_x, double seed_y,
		const struct ps5wl_guest_box *output, int toplevel_left, int toplevel_top,
		double *surface_x, double *surface_y);
bool ps5wl_guest_pointer_route_absolute(struct ps5wl_guest_pointer *pointer,
		double normalized_x, double normalized_y,
		const struct ps5wl_guest_box *output, int toplevel_left, int toplevel_top,
		double *surface_x, double *surface_y);

#endif
