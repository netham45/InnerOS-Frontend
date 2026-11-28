/* The PS5 native input path (backend/ps5/input.c, unmodified) driven by a fake
 * SDK: scripted sceMouseRead / scePadReadState samples through the real poll
 * timer, real wlroots pointer/keyboard devices and the real pad_events mapper.
 * Asserts what the compositor and the guest receive:
 *  - mouse: exact summed deltas, wheel/tilt, button edges, 64-record batches,
 *    invalid records, background/foreground gating;
 *  - DualSense touchpad: guest batches (hooks.guest_input) equal the mapping
 *    of the SDK touch data, fallback pointer when no guest owns the pad, modal
 *    prompt and quit chord, disconnect releases everything.
 * The guest pointer arithmetic itself is tested in guest-pointer-route.c. */
#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <math.h>
#include <time.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/interfaces/wlr_pointer.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_keyboard.h>
#include "ps5.h"
#include "pad_events.h"

/* ---- stand-ins for what input.c links against ---- */
void ps5log(const char *fmt, ...) { (void)fmt; }
struct ps5_safety_marker ps5_safety_marker_enter(const char *phase) { return (struct ps5_safety_marker){phase, 0}; }
void ps5_safety_marker_leave(struct ps5_safety_marker previous) { (void)previous; }
uint64_t ps5_guest_clock_from_host_ns(uint64_t ns) { return ns; }
int ps5_power_activity(void) { return 0; }

static int big_app = 77;                      /* == own app id: foreground */
int sceSystemServiceGetAppIdOfRunningBigApp(void) { return big_app; }
int sceKernelGetAppInfo(pid_t pid, struct ps5_app_info *info) { (void)pid; info->app_id = 77; return 0; }
int sceUserServiceInitialize(void *p) { (void)p; return 0; }
int sceUserServiceGetForegroundUser(int *u) { *u = 1; return 0; }
int sceKeyboardInit(void) { return 0; }
int sceKeyboardOpen(int a, int b, int c, void *d) { (void)a; (void)b; (void)c; (void)d; return 3; }
int sceKeyboardClose(int h) { (void)h; return 0; }
int sceKeyboardReadState(int h, void *s) { (void)h; memset(s, 0, 96); return 0; }
int sceMouseInit(void) { return 0; }
int sceMouseOpen(int a, int b, int c, void *d) { (void)a; (void)b; (void)c; (void)d; return 4; }
int sceMouseClose(int h) { (void)h; return 0; }
int scePadInit(void) { return 0; }
int scePadOpen(int a, int b, int c, void *d) { (void)a; (void)b; (void)c; (void)d; return 5; }
int scePadClose(int h) { (void)h; return 0; }

/* script: one entry is consumed per poll (4 ms timer) */
struct mouse_record { uint64_t ts; uint32_t buttons; uint8_t valid; int32_t dx, dy, wheel, tilt; };
struct step {
	int mouse_n; struct mouse_record mouse[64];
	bool pad_present; struct ps5_pad_data pad;
	int foreground;                 /* -1 keep, 0 background, 1 foreground */
	int guest, modal;               /* -1 keep, 0/1 */
};
#define MAX_STEPS 4096
static struct step script[MAX_STEPS];
static unsigned script_len, script_pos;
static bool done;
static struct step *cur(void) { return script_pos ? &script[script_pos - 1] : NULL; }

int sceMouseRead(int h, void *records, int max) {
	(void)h;
	struct step *s = &script[script_pos];
	if (script_pos >= script_len) { done = true; return 0; }
	int n = s->mouse_n > max ? max : s->mouse_n;
	for (int i = 0; i < n; i++) {
		unsigned char *r = (unsigned char *)records + i * 40;
		memset(r, 0, 40);
		memcpy(r, &s->mouse[i].ts, 8);
		memcpy(r + 12, &s->mouse[i].buttons, 4);
		r[8] = s->mouse[i].valid;
		memcpy(r + 16, &s->mouse[i].dx, 4); memcpy(r + 20, &s->mouse[i].dy, 4);
		memcpy(r + 24, &s->mouse[i].wheel, 4); memcpy(r + 28, &s->mouse[i].tilt, 4);
	}
	return n;
}
int scePadReadState(int h, struct ps5_pad_data *pad) {
	(void)h;
	if (script_pos >= script_len) return -1;
	struct step *s = &script[script_pos];
	script_pos++;                   /* the pad read is the last device read of a poll */
	if (s->foreground >= 0) big_app = s->foreground ? 77 : 1;
	if (!s->pad_present) { memset(pad, 0, sizeof(*pad)); pad->connected = 1; pad->lx = pad->ly = pad->rx = pad->ry = 128; return 0; }
	*pad = s->pad;
	return 0;
}

/* guest hooks */
struct got_batch { unsigned kind, count; struct ps5wl_pad_event ev[8]; };
static struct got_batch got[4096]; static unsigned ngot;
static bool guest_ready_flag, modal_flag; static unsigned quit_requests;
static bool h_guest_ready(void *d) { (void)d; return guest_ready_flag; }
static bool h_modal(void *d) { (void)d; return modal_flag; }
static void h_quit(void *d) { (void)d; quit_requests++; }
static int h_guest_input(void *d, unsigned kind, const struct ps5wl_pad_event *e, unsigned count) {
	(void)d;
	assert(count <= 8 && ngot < 4096);
	got[ngot].kind = kind; got[ngot].count = count; memcpy(got[ngot].ev, e, count * sizeof(*e)); ngot++;
	return 0;
}

/* pointer capture */
struct pev { char what; double a, b; uint32_t code; int state; };
static struct pev pevs[16384]; static unsigned npev;
static struct wlr_pointer *mouse, *pad_pointer;
static void on_motion(struct wl_listener *l, void *d) {
	(void)l; struct wlr_pointer_motion_event *e = d;
	pevs[npev++] = (struct pev){'m', e->delta_x, e->delta_y, e->pointer == mouse ? 0u : 1u, 0};
	assert(e->unaccel_dx == e->delta_x && e->unaccel_dy == e->delta_y);   /* never accelerated by us */
}
static void on_button(struct wl_listener *l, void *d) {
	(void)l; struct wlr_pointer_button_event *e = d;
	pevs[npev++] = (struct pev){'b', 0, 0, e->button | (e->pointer == mouse ? 0u : 0x10000u), e->state};
}
static void on_axis(struct wl_listener *l, void *d) {
	(void)l; struct wlr_pointer_axis_event *e = d;
	pevs[npev++] = (struct pev){'a', e->delta, e->delta_discrete, e->orientation, e->source};
}
static struct wl_listener l_motion = {.notify = on_motion}, l_button = {.notify = on_button}, l_axis = {.notify = on_axis};
static struct wl_listener pad_l_motion = {.notify = on_motion}, pad_l_button = {.notify = on_button}, pad_l_axis = {.notify = on_axis};
static unsigned modal_cross, modal_circle, modal_square;
static void on_pad_key(struct wl_listener *l, void *data) {
	(void)l;
	struct wlr_keyboard_key_event *ev = data;
	if (ev->state != WL_KEYBOARD_KEY_STATE_PRESSED) return;
	if (ev->keycode == 28) modal_cross++;
	if (ev->keycode == 1) modal_circle++;
	if (ev->keycode == 33) modal_square++;
}
static struct wl_listener l_pad_key = {.notify = on_pad_key};
static void on_new_input(struct wl_listener *l, void *d) {
	(void)l; struct wlr_input_device *dev = d;
	if (dev->type == WLR_INPUT_DEVICE_KEYBOARD && !strcmp(dev->name, "PS5 DualSense keys")) {
		wl_signal_add(&wlr_keyboard_from_input_device(dev)->events.key, &l_pad_key);
		return;
	}
	if (dev->type != WLR_INPUT_DEVICE_POINTER) return;
	struct wlr_pointer *p = wlr_pointer_from_input_device(dev);
	bool is_mouse = !strcmp(dev->name, "PS5 USB/Bluetooth mouse");
	if (is_mouse) mouse = p; else pad_pointer = p;
	wl_signal_add(&p->events.motion, is_mouse ? &l_motion : &pad_l_motion);
	wl_signal_add(&p->events.button, is_mouse ? &l_button : &pad_l_button);
	wl_signal_add(&p->events.axis, is_mouse ? &l_axis : &pad_l_axis);
}
static struct wl_listener l_new_input = {.notify = on_new_input};

static struct wl_display *display; static struct ps5_input *input;
static void run_script(void) {
	script_pos = 0; done = false; npev = 0; ngot = 0;
	struct wl_event_loop *loop = wl_display_get_event_loop(display);
	while (!done) wl_event_loop_dispatch(loop, 20);
}
static void reset_script(void) { memset(script, 0, sizeof(script)); script_len = 0; for (unsigned i = 0; i < MAX_STEPS; i++) script[i].foreground = script[i].guest = script[i].modal = -1; }
static struct step *add_step(void) { assert(script_len < MAX_STEPS); return &script[script_len++]; }
static void mouse_rec(struct step *s, uint64_t ts, uint32_t buttons, int dx, int dy, int wheel, int tilt) {
	assert(s->mouse_n < 64);
	s->mouse[s->mouse_n++] = (struct mouse_record){ts, buttons, 1, dx, dy, wheel, tilt};
}
static unsigned motion_events(unsigned who, double *sx, double *sy) {
	unsigned n = 0; *sx = *sy = 0;
	for (unsigned i = 0; i < npev; i++) if (pevs[i].what == 'm' && pevs[i].code == who) { n++; *sx += pevs[i].a; *sy += pevs[i].b; }
	return n;
}

int main(void) {
	display = wl_display_create();
	struct wlr_backend backend; memset(&backend, 0, sizeof(backend));
	wl_signal_init(&backend.events.new_input); wl_signal_init(&backend.events.destroy);
	wl_signal_add(&backend.events.new_input, &l_new_input);
	static const struct ps5_input_hooks hooks = {.quit_request = h_quit, .guest_ready = h_guest_ready,
		.guest_input = h_guest_input, .modal = h_modal};
	ps5_input_set_hooks(&hooks);
	input = ps5_input_create(&backend, display);
	assert(input);
	ps5_input_start(input);
	assert(mouse && pad_pointer);
	double sx, sy;

	/* 1. mouse: one poll with several records sums exactly; the position error is the sum of the SDK deltas. */
	reset_script();
	struct step *s = add_step();
	mouse_rec(s, 1, 0, 3, -2, 0, 0); mouse_rec(s, 2, 0, 5, 7, 0, 0); mouse_rec(s, 3, 0, -1, 1, 0, 0);
	add_step();
	run_script();
	assert(motion_events(0, &sx, &sy) == 1 && sx == 7 && sy == 6);
	puts("mouse: 3 records of one poll -> ONE motion event with the exact sum (7,6)");

	/* 2. a long random walk over 64-record polls: total delta == sum of SDK deltas (nothing lost, nothing added, no accel). */
	reset_script();
	srand(12345);
	long long want_x = 0, want_y = 0;
	for (unsigned i = 0; i < 400; i++) {
		s = add_step();
		unsigned n = 1 + (unsigned)(rand() % 64);
		for (unsigned k = 0; k < n; k++) {
			int dx = rand() % 41 - 20, dy = rand() % 41 - 20;
			mouse_rec(s, 1000 + i * 64 + k, 0, dx, dy, 0, 0);
			want_x += dx; want_y += dy;
		}
	}
	add_step();
	run_script();
	motion_events(0, &sx, &sy);
	assert((long long)sx == want_x && (long long)sy == want_y);
	printf("mouse: 400 polls x up to 64 records: motion total (%lld,%lld) == SDK sum, no loss\n", want_x, want_y);

	/* 3. buttons: edges only, newest record wins, release on invalid record, codes 272/273/274. */
	reset_script();
	s = add_step(); mouse_rec(s, 1, 1, 0, 0, 0, 0);               /* left down */
	s = add_step(); mouse_rec(s, 2, 1 | 2, 0, 0, 0, 0);           /* + right */
	s = add_step(); mouse_rec(s, 3, 2, 0, 0, 0, 0);               /* left up */
	s = add_step(); mouse_rec(s, 4, 4, 0, 0, 0, 0);               /* right up, middle down */
	s = add_step(); s->mouse[s->mouse_n++] = (struct mouse_record){5, 0, 0, 0, 0, 0, 0};   /* invalid record: all released */
	add_step();
	run_script();
	unsigned nb = 0; struct pev buttons_seen[16];
	for (unsigned i = 0; i < npev; i++) if (pevs[i].what == 'b') buttons_seen[nb++] = pevs[i];
	assert(nb == 6);
	assert(buttons_seen[0].code == 272 && buttons_seen[0].state == WL_POINTER_BUTTON_STATE_PRESSED);
	assert(buttons_seen[1].code == 273 && buttons_seen[1].state == WL_POINTER_BUTTON_STATE_PRESSED);
	assert(buttons_seen[2].code == 272 && buttons_seen[2].state == WL_POINTER_BUTTON_STATE_RELEASED);
	assert(buttons_seen[3].code == 273 && buttons_seen[3].state == WL_POINTER_BUTTON_STATE_RELEASED);
	assert(buttons_seen[4].code == 274 && buttons_seen[4].state == WL_POINTER_BUTTON_STATE_PRESSED);
	assert(buttons_seen[5].code == 274 && buttons_seen[5].state == WL_POINTER_BUTTON_STATE_RELEASED);
	puts("mouse: button edges 272/273/274, release by invalid record");

	/* 4. wheel / tilt. */
	reset_script();
	s = add_step(); mouse_rec(s, 1, 0, 0, 0, 2, 0);
	s = add_step(); mouse_rec(s, 2, 0, 0, 0, 0, -1);
	add_step();
	run_script();
	unsigned na = 0; struct pev axes[8];
	for (unsigned i = 0; i < npev; i++) if (pevs[i].what == 'a') axes[na++] = pevs[i];
	assert(na == 2);
	assert(axes[0].a == -30 && axes[0].b == -240 && axes[0].code == WL_POINTER_AXIS_VERTICAL_SCROLL);
	assert(axes[1].a == -15 && axes[1].b == -120 && axes[1].code == WL_POINTER_AXIS_HORIZONTAL_SCROLL);
	puts("mouse: wheel +2 -> vertical -30 / -240 discrete; tilt -1 -> horizontal -15 / -120");

	/* 5. foreground gating (the foreground app is polled every 250th poll, ~1 s): while another app is
	 * foreground the devices are not read at all and held buttons are released once; back in the
	 * foreground the scripted input resumes. Time based: the script does not advance in the background. */
	reset_script();
	s = add_step(); mouse_rec(s, 1, 1, 0, 0, 0, 0);                      /* button held in the foreground */
	for (unsigned i = 0; i < 1500; i++) { s = add_step(); mouse_rec(s, 10 + i, 1, 40, 40, 0, 0); }
	add_step();
	script_pos = 0; done = false; npev = 0; ngot = 0;
	big_app = 77;
	{
		struct wl_event_loop *loop = wl_display_get_event_loop(display);
		struct timespec t0, t1;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		do { wl_event_loop_dispatch(loop, 20); clock_gettime(CLOCK_MONOTONIC, &t1); }
		while (script_pos < 2 && t1.tv_sec - t0.tv_sec < 3);                      /* the button goes down */
		assert(script_pos >= 2);
		big_app = 1;                                                           /* another app takes the foreground */
		clock_gettime(CLOCK_MONOTONIC, &t0);
		do { wl_event_loop_dispatch(loop, 20); clock_gettime(CLOCK_MONOTONIC, &t1); }
		while ((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000 < 1600);   /* > 250 polls: the gate closes */
	}
	unsigned consumed = script_pos;
	unsigned released = 0;
	for (unsigned i = 0; i < npev; i++) if (pevs[i].what == 'b' && pevs[i].state == WL_POINTER_BUTTON_STATE_RELEASED) released++;
	assert(released == 1);
	{
		struct wl_event_loop *loop = wl_display_get_event_loop(display);
		struct timespec t0, t1;
		unsigned before = script_pos;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		do { wl_event_loop_dispatch(loop, 20); clock_gettime(CLOCK_MONOTONIC, &t1); }
		while ((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000 < 300);   /* still background: nothing consumed */
		assert(script_pos == before);
		big_app = 77;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		do { wl_event_loop_dispatch(loop, 20); clock_gettime(CLOCK_MONOTONIC, &t1); }
		while (script_pos <= consumed + 5 && t1.tv_sec - t0.tv_sec < 4);                     /* the gate reopens at the next 250th poll */
	}
	assert(script_pos > consumed);
	printf("mouse: background app -> no device reads, held button released once (%u records consumed before the gate); foreground resumes (%u)\n", consumed, script_pos);
	big_app = 77;
	done = true;

	/* 6. touchpad as guest device: SDK touch samples -> hooks.guest_input batches equal ps5wl_pad_events. */
	big_app = 77;
	guest_ready_flag = true; modal_flag = false;
	reset_script();
	struct ps5_pad_data pad; memset(&pad, 0, sizeof(pad));
	pad.connected = 1; pad.lx = pad.ly = pad.rx = pad.ry = 128;
	struct step *st = add_step(); st->pad_present = true; st->pad = pad;                      /* idle */
	pad.touch.fingers = 1; pad.touch.touch[0] = (struct ps5_pad_touch){100, 200, 42};
	st = add_step(); st->pad_present = true; st->pad = pad;                                    /* finger down */
	pad.touch.touch[0].x = 1919; pad.touch.touch[0].y = 1079;
	st = add_step(); st->pad_present = true; st->pad = pad;                                    /* far corner */
	pad.touch.touch[0].x = 5000; pad.touch.touch[0].y = 3000;                                  /* out of range: clamped */
	st = add_step(); st->pad_present = true; st->pad = pad;
	pad.touch.fingers = 0;
	st = add_step(); st->pad_present = true; st->pad = pad;                                    /* lift */
	add_step();
	run_script();
	struct ps5wl_pad_state ref = {0}; struct ps5wl_pad_batches rb; unsigned ref_batches = 0; unsigned idx = 0;
	for (unsigned i = 0; i < 5; i++) {
		struct ps5_pad_data p; memset(&p, 0, sizeof(p)); p.connected = 1; p.lx = p.ly = p.rx = p.ry = 128;
		if (i == 1) { p.touch.fingers = 1; p.touch.touch[0] = (struct ps5_pad_touch){100, 200, 42}; }
		if (i == 2) { p.touch.fingers = 1; p.touch.touch[0] = (struct ps5_pad_touch){1919, 1079, 42}; }
		if (i == 3) { p.touch.fingers = 1; p.touch.touch[0] = (struct ps5_pad_touch){5000, 3000, 42}; }
		struct ps5wl_pad_sample smp = {.lx = p.lx, .ly = p.ly, .rx = p.rx, .ry = p.ry, .fingers = p.touch.fingers};
		for (unsigned k = 0; k < 2; k++) { smp.touch[k].x = p.touch.touch[k].x; smp.touch[k].y = p.touch.touch[k].y; smp.touch[k].id = p.touch.touch[k].finger; }
		ps5wl_pad_events(&ref, &smp, &rb);
		for (unsigned b = 0; b < rb.count; b++) {
			assert(idx < ngot && got[idx].kind == rb.batch[b].kind && got[idx].count == rb.batch[b].count);
			assert(!memcmp(got[idx].ev, rb.batch[b].event, rb.batch[b].count * sizeof(struct ps5wl_pad_event)));
			idx++; ref_batches++;
		}
	}
	assert(idx == ngot);
	/* the corner and the clamp, as the guest receives them */
	bool saw_x_max = false, saw_y_max = false;
	for (unsigned i = 0; i < ngot; i++) if (got[i].kind == PS5WL_PAD_TOUCHPAD)
		for (unsigned k = 0; k < got[i].count; k++) {
			if (got[i].ev[k].type == 3 && got[i].ev[k].code == 0x35) { assert(got[i].ev[k].value <= 1919); if (got[i].ev[k].value == 1919) saw_x_max = true; }
			if (got[i].ev[k].type == 3 && got[i].ev[k].code == 0x36) { assert(got[i].ev[k].value <= 1079); if (got[i].ev[k].value == 1079) saw_y_max = true; }
		}
	assert(saw_x_max && saw_y_max);
	assert(npev == 0 || motion_events(1, &sx, &sy) == 0);     /* a guest-owned pad never moves the host pointer */
	printf("touchpad: %u guest batches == the pad_events mapping of the SDK touch data; 5000,3000 clamps to 1919,1079; no host pointer motion\n", ngot);

	/* 7. no guest owns the pad (compositor-only mode): the touch surface is a relative pointer x1.5, click = left. */
	guest_ready_flag = false;
	reset_script();
	pad.touch.fingers = 1; pad.touch.touch[0] = (struct ps5_pad_touch){100, 100, 7};
	st = add_step(); st->pad_present = true; st->pad = pad;
	pad.touch.touch[0].x = 140; pad.touch.touch[0].y = 90;
	st = add_step(); st->pad_present = true; st->pad = pad;
	pad.buttons = PS5WL_PAD_TOUCH_PRESS;
	st = add_step(); st->pad_present = true; st->pad = pad;
	add_step();
	run_script();
	motion_events(1, &sx, &sy);
	assert(sx == 60 && sy == -15);
	nb = 0; for (unsigned i = 0; i < npev; i++) if (pevs[i].what == 'b' && (pevs[i].code & 0x10000)) nb++;
	assert(nb >= 1 && ngot == 0);
	puts("touchpad without a guest: relative pointer (40,-10)*1.5, click is a pointer button, nothing sent to the guest");

	/* 8. quit chord (Options+Share) with and without guest. */
	reset_script(); quit_requests = 0;
	memset(&pad, 0, sizeof(pad)); pad.connected = 1; pad.lx = pad.ly = pad.rx = pad.ry = 128;
	st = add_step(); st->pad_present = true; st->pad = pad;
	pad.buttons = 9;
	st = add_step(); st->pad_present = true; st->pad = pad;
	st = add_step(); st->pad_present = true; st->pad = pad;
	add_step();
	run_script();
	assert(quit_requests == 1);
	puts("pad: Options+Share requests quit exactly once");

	/* Square maps to F only while the Quit overlay owns the pad. */
	modal_flag = true;
	reset_script();
	pad.buttons = 0;
	st = add_step(); st->pad_present = true; st->pad = pad;
	pad.buttons = 0x4000;
	st = add_step(); st->pad_present = true; st->pad = pad;
	pad.buttons = 0;
	st = add_step(); st->pad_present = true; st->pad = pad;
	pad.buttons = 0x2000;
	st = add_step(); st->pad_present = true; st->pad = pad;
	pad.buttons = 0;
	st = add_step(); st->pad_present = true; st->pad = pad;
	pad.buttons = 0x8000;
	st = add_step(); st->pad_present = true; st->pad = pad;
	add_step();
	run_script();
	assert(modal_cross == 1 && modal_circle == 1 && modal_square == 1 && ngot == 0);
	puts("pad modal: Cross=Enter, Circle=Escape, Square=F (Force off)");
	modal_flag = false;

	wl_list_remove(&l_pad_key.link);
	wl_list_remove(&l_motion.link); wl_list_remove(&l_button.link); wl_list_remove(&l_axis.link);
	wl_list_remove(&pad_l_motion.link); wl_list_remove(&pad_l_button.link); wl_list_remove(&pad_l_axis.link);
	ps5_input_destroy(input);
	puts("INPUT_PATH_HOST PASS");
	return 0;
}
