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

#endif
