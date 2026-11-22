#include "guest_pointer.h"

static double clamp(double value, double min, double max) {
	return value < min ? min : value > max ? max : value;
}

void ps5wl_guest_pointer_set(struct ps5wl_guest_pointer *pointer,
		double x, double y, int left, int top, int width, int height) {
	if (width <= 0 || height <= 0)
		return;
	pointer->x = clamp(x, left, (double)left + width - 1);
	pointer->y = clamp(y, top, (double)top + height - 1);
	pointer->initialized = true;
}

void ps5wl_guest_pointer_move(struct ps5wl_guest_pointer *pointer,
		double dx, double dy, int left, int top, int width, int height) {
	if (!pointer->initialized || width <= 0 || height <= 0)
		return;
	ps5wl_guest_pointer_set(pointer, pointer->x + dx, pointer->y + dy,
		left, top, width, height);
}
