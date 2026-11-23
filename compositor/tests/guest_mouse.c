#include "../src/guest_mouse.h"

#include <assert.h>
#include <linux/input-event-codes.h>
#include <string.h>

#define EV(o, i, t, c, v) assert((o)[i].type == (t) && (o)[i].code == (c) && (o)[i].value == (v))

int main(void) {
	struct ps5wl_guest_mouse m;
	struct ps5wl_pad_event o[PS5WL_GUEST_MOUSE_MAX];
	unsigned n;

	/* whole counts pass through unchanged, both axes, signs kept */
	memset(&m, 0, sizeof m);
	n = ps5wl_guest_mouse_motion(&m, 7, -3, o);
	assert(n == 2);
	EV(o, 0, EV_REL, REL_X, 7);
	EV(o, 1, EV_REL, REL_Y, -3);
	n = ps5wl_guest_mouse_motion(&m, 0, 5, o);
	assert(n == 1);
	EV(o, 0, EV_REL, REL_Y, 5);
	assert(ps5wl_guest_mouse_motion(&m, 0, 0, o) == 0);

	/* fractions accumulate and are never lost, in either direction */
	memset(&m, 0, sizeof m);
	assert(ps5wl_guest_mouse_motion(&m, 0.4, -0.4, o) == 0);
	assert(ps5wl_guest_mouse_motion(&m, 0.4, -0.4, o) == 0);
	n = ps5wl_guest_mouse_motion(&m, 0.4, -0.4, o);
	assert(n == 2);
	EV(o, 0, EV_REL, REL_X, 1);
	EV(o, 1, EV_REL, REL_Y, -1);
	int sum = 0;
	for (int i = 0; i < 1000; ++i)
		if ((n = ps5wl_guest_mouse_motion(&m, 0.3, 0, o)))
			sum += o[0].value;
	assert(sum == 300);

	/* buttons: evdev codes, state tracked, repeats and foreign codes dropped */
	memset(&m, 0, sizeof m);
	n = ps5wl_guest_mouse_button(&m, BTN_LEFT, true, o);
	assert(n == 1);
	EV(o, 0, EV_KEY, BTN_LEFT, 1);
	assert(ps5wl_guest_mouse_button(&m, BTN_LEFT, true, o) == 0);
	assert(ps5wl_guest_mouse_button(&m, BTN_RIGHT, false, o) == 0);
	assert(ps5wl_guest_mouse_button(&m, KEY_A, true, o) == 0);
	assert(ps5wl_guest_mouse_button(&m, BTN_TOUCH, true, o) == 0);
	n = ps5wl_guest_mouse_button(&m, BTN_MIDDLE, true, o);
	assert(n == 1);
	EV(o, 0, EV_KEY, BTN_MIDDLE, 1);
	n = ps5wl_guest_mouse_button(&m, BTN_LEFT, false, o);
	assert(n == 1);
	EV(o, 0, EV_KEY, BTN_LEFT, 0);
	assert(ps5wl_guest_mouse_button(&m, BTN_EXTRA, true, o) == 1);

	/* a pointer that leaves the guest releases what is still down, lowest first, then nothing */
	n = ps5wl_guest_mouse_release_one(&m, o);
	assert(n == 1);
	EV(o, 0, EV_KEY, BTN_MIDDLE, 0);
	n = ps5wl_guest_mouse_release_one(&m, o);
	assert(n == 1);
	EV(o, 0, EV_KEY, BTN_EXTRA, 0);
	assert(ps5wl_guest_mouse_release_one(&m, o) == 0 && m.pressed == 0);

	/* vertical wheel: wl_pointer down (+) is evdev negative; one notch = 120 hi-res + one REL_WHEEL */
	memset(&m, 0, sizeof m);
	n = ps5wl_guest_mouse_axis(&m, false, 15, 120, o);
	assert(n == 2);
	EV(o, 0, EV_REL, REL_WHEEL_HI_RES, -120);
	EV(o, 1, EV_REL, REL_WHEEL, -1);
	n = ps5wl_guest_mouse_axis(&m, false, -30, -240, o);
	assert(n == 2);
	EV(o, 0, EV_REL, REL_WHEEL_HI_RES, 240);
	EV(o, 1, EV_REL, REL_WHEEL, 2);
	/* horizontal keeps its sign */
	n = ps5wl_guest_mouse_axis(&m, true, 15, 120, o);
	assert(n == 2);
	EV(o, 0, EV_REL, REL_HWHEEL_HI_RES, 120);
	EV(o, 1, EV_REL, REL_HWHEEL, 1);

	/* continuous scrolling (no discrete value): 15 units per notch, the partial notch is carried */
	memset(&m, 0, sizeof m);
	n = ps5wl_guest_mouse_axis(&m, false, 6, 0, o);        /* 48 hi-res up to now */
	assert(n == 1);
	EV(o, 0, EV_REL, REL_WHEEL_HI_RES, -48);
	n = ps5wl_guest_mouse_axis(&m, false, 6, 0, o);        /* 96 */
	assert(n == 1);
	n = ps5wl_guest_mouse_axis(&m, false, 6, 0, o);        /* 144: crosses a notch */
	assert(n == 2);
	EV(o, 0, EV_REL, REL_WHEEL_HI_RES, -48);
	EV(o, 1, EV_REL, REL_WHEEL, -1);
	assert(ps5wl_guest_mouse_axis(&m, false, 0, 0, o) == 0);

	/* a wheel reversal does not spend the carried part twice */
	memset(&m, 0, sizeof m);
	assert(ps5wl_guest_mouse_axis(&m, false, 9, 0, o) == 1);    /* -72 */
	n = ps5wl_guest_mouse_axis(&m, false, -9, 0, o);            /* +72: back to 0 */
	assert(n == 1);
	EV(o, 0, EV_REL, REL_WHEEL_HI_RES, 72);
	assert(m.wheel_rem[0] == 0);
	return 0;
}
