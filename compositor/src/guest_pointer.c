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

bool ps5wl_guest_pointer_route_motion(struct ps5wl_guest_pointer *pointer,
		double dx, double dy, double seed_x, double seed_y,
		const struct ps5wl_guest_box *output, int toplevel_left, int toplevel_top,
		double *surface_x, double *surface_y) {
	if (output->width <= 0 || output->height <= 0)
		return false;
	if (!pointer->initialized)
		ps5wl_guest_pointer_set(pointer, seed_x, seed_y, output->x, output->y,
			output->width, output->height);
	ps5wl_guest_pointer_move(pointer, dx, dy, output->x, output->y,
		output->width, output->height);
	*surface_x = pointer->x - toplevel_left;
	*surface_y = pointer->y - toplevel_top;
	return true;
}

bool ps5wl_guest_pointer_route_absolute(struct ps5wl_guest_pointer *pointer,
		double normalized_x, double normalized_y,
		const struct ps5wl_guest_box *output, int toplevel_left, int toplevel_top,
		double *surface_x, double *surface_y) {
	if (output->width <= 0 || output->height <= 0)
		return false;
	ps5wl_guest_pointer_set(pointer, output->x + normalized_x * output->width,
		output->y + normalized_y * output->height, output->x, output->y,
		output->width, output->height);
	*surface_x = pointer->x - toplevel_left;
	*surface_y = pointer->y - toplevel_top;
	return true;
}
