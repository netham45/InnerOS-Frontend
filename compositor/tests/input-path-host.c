/* The PS5 native input path (backend/ps5/input.c, unmodified) driven by a fake
 * SDK: scripted sceMouseRead / scePadReadState samples through the real poll
 * timer, real wlroots pointer/keyboard devices and the real pad_events mapper.
 * Asserts what the compositor and the guest receive:
 *  - mouse: exact summed deltas, wheel/tilt, button edges, 64-record batches,
 *    invalid records, background/foreground gating;
 *  - DualSense touchpad: guest batches (hooks.lane_post, from the guest lane) equal the mapping
 *    of the SDK touch data, fallback pointer when no guest owns the pad, modal
 *    prompt and quit chord, disconnect releases everything.
 * The guest pointer arithmetic itself is tested in guest-pointer-route.c. */
#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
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
void ps5_profile_input_event(uint32_t event_ms) { (void)event_ms; }

static int big_app = 77;                      /* == own app id: foreground */
int sceSystemServiceGetAppIdOfRunningBigApp(void) { return big_app; }
int sceKernelGetAppInfo(pid_t pid, struct ps5_app_info *info) { (void)pid; info->app_id = 77; return 0; }
int sceUserServiceInitialize(void *p) { (void)p; return 0; }
static int foreground_user = 1;
static unsigned foreground_queries;
int sceUserServiceGetForegroundUser(int *u) { foreground_queries++; *u = foreground_user; return 0; }
static int users[PS5WL_PAD_COUNT] = {2, 1, 3, 4};
int sceUserServiceGetLoginUserIdList(int ids[4]) { memcpy(ids, users, sizeof(users)); return 0; }
int sceKeyboardInit(void) { return 0; }
static unsigned keyboard_opens, mouse_opens;
static int keyboard_user, mouse_user;
static int keyboard_fail_user = -1;
int sceKeyboardOpen(int user, int b, int c, void *d) {
	(void)b; (void)c; (void)d;
	keyboard_opens++; keyboard_user = user;
	return user == keyboard_fail_user ? -1 : 3;
}
static unsigned keyboard_closes, mouse_closes;
static int keyboard_read_rc, mouse_read_rc;     /* nonzero / negative: the SDK read fails */
int sceKeyboardClose(int h) { (void)h; keyboard_closes++; return 0; }
int sceKeyboardReadState(int h, void *s) { (void)h; if (keyboard_read_rc) return keyboard_read_rc; memset(s, 0, 96); return 0; }
int sceMouseInit(void) { return 0; }
int sceMouseOpen(int user, int b, int c, void *d) {
	(void)b; (void)c; (void)d;
	mouse_opens++; mouse_user = user; return 4;
}
int sceMouseClose(int h) { (void)h; mouse_closes++; return 0; }
int scePadInit(void) { return 0; }
int sceMbusSetHidPermittedUsableMode(int mode) { assert(mode == 1); return 0; }
static bool privileged, ds4_refused;    /* user 2's DualShock 4 answers a privileged reader only */
static unsigned privileged_reads;
int scePadSetProcessPrivilege(int on) { privileged = on != 0; return 0; }
static bool pad_open[10];
static unsigned lights[10], vibration_modes[10];
static struct ps5_pad_color pad_color[10];
static struct ps5_pad_vibration motors[10];
int scePadOpen(int user, int type, int index, void *p) {
	assert(user > 0 && user < 10 && type == 0 && index == 0 && !p && !pad_open[user]);
	pad_open[user] = true;
	return 4 + user;
}
int scePadClose(int h) { assert(pad_open[h - 4]); pad_open[h - 4] = false; return 0; }
int scePadSetLightBar(int h, const struct ps5_pad_color *c) {
	assert(pad_open[h - 4]); lights[h - 4]++; pad_color[h - 4] = *c; return 0;
}
int scePadSetVibrationMode(int h, int m) {
	assert(pad_open[h - 4] && m == 2); vibration_modes[h - 4]++; return 0;
}
int scePadSetVibration(int h, const struct ps5_pad_vibration *v) {
	assert(pad_open[h - 4]); motors[h - 4] = *v; return 0;
}
/* The library's device record, per user: DualSense, DualShock 4 on Bluetooth, DualSense Edge, a pad of another maker, and user 9's
 * Access controller.  The record starts at the kernel pad entry's transport byte (1 = Bluetooth) with the address at byte 8. */
#define DS4_ADDR 0x1c66d2a15f3dull
int scePadGetDeviceId(int h, int *id) { assert(pad_open[h - 4]); *id = 100 + h - 4; return 0; }
int scePadGetDeviceInfo(int id, void *out) {
	static const struct { uint16_t vendor, product; uint8_t transport; uint64_t addr; } models[10] = {
		[1] = { 0x054c, 0x0ce6, 1, 0x1111 }, [2] = { 0x054c, 0x09cc, 1, DS4_ADDR }, [3] = { 0x054c, 0x0df2, 0, 0 }, [4] = { 0x0f0d, 0x0ce6, 1, 0x4444 },
		[9] = { 0x054c, 0x0e5f, 1, 0x9999 },
	};
	unsigned char *r = out;
	assert(id > 100 && id < 110);
	r[0] = models[id - 100].transport;
	for (unsigned i = 0; i < 8; i++) r[8 + i] = (unsigned char)(models[id - 100].addr >> (8 * i));
	r[16] = (unsigned char)models[id - 100].vendor; r[17] = (unsigned char)(models[id - 100].vendor >> 8);
	r[18] = (unsigned char)models[id - 100].product; r[19] = (unsigned char)(models[id - 100].product >> 8);
	return 0;
}

/* script: one entry is consumed per poll (4 ms timer) */
struct mouse_record { uint64_t ts; uint32_t buttons; uint8_t valid; int32_t dx, dy, wheel, tilt; };
struct step {
	int mouse_n; struct mouse_record mouse[64];
	bool pad_present; struct ps5_pad_data pad;
	struct ps5_pad_data extra[3];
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
	if (mouse_read_rc) return mouse_read_rc;
	struct step *s = &script[script_pos];
	if (script_pos >= script_len) { done = true; return 0; }
	script_pos++;
	if (s->foreground >= 0) big_app = s->foreground ? 77 : 1;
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
	const int user = h - 4;
	assert(pad_open[user]);
	struct step *s = cur();
	if (!s) return 0;
	assert(!privileged || user != 1);       /* a connected DualSense is never read privileged */
	if (user == 2 && privileged) privileged_reads++;
	if (user != 1) { *pad = s->extra[user == 9 ? 0 : user - 2]; if (user == 2 && ds4_refused && !privileged) pad->connected = 0; return 0; }
	if (!s->pad_present) { memset(pad, 0, sizeof(*pad)); pad->connected = 1; pad->lx = pad->ly = pad->rx = pad->ry = 128; return 0; }
	*pad = s->pad;
	return 0;
}

/* guest hooks */
struct got_batch { unsigned kind, count; struct ps5wl_pad_event ev[8]; };
static struct got_batch got[4096]; static unsigned ngot;
static bool modal_flag; static unsigned quit_requests;
static bool published[PS5WL_PAD_COUNT];
static unsigned attaches[PS5WL_PAD_COUNT], detaches[PS5WL_PAD_COUNT];
static struct ps5wl_pad_rumble rumble[PS5WL_PAD_COUNT];
/* The compositor loop's published route (the pointer and the keyboard stay the compositor's in this test): the guest runs (hot-plug
 * reaches it) and owns the pads or not. */
static void set_guest(bool running, bool pad_owned) {
	const struct ps5_input_route route = { .running = running, .pad = pad_owned, .toplevels = 1 };
	ps5_input_set_route(&route);
}
static const char *published_name[PS5WL_PAD_COUNT];
static int h_guest_present(unsigned slot, bool connected, const char *name) {
	assert(slot < PS5WL_PAD_COUNT && published[slot] != connected);
	published[slot] = connected;
	published_name[slot] = connected ? name : NULL;
	if (connected) attaches[slot]++; else { detaches[slot]++; rumble[slot] = (struct ps5wl_pad_rumble){0}; }
	return 0;
}
static int h_guest_rumble(struct ps5wl_pad_rumble *out) { memcpy(out, rumble, sizeof(rumble)); return 0; }
/* The core's DualShock 4 rumble: what it was last told, and how often. */
static unsigned ds4_calls, ds4_player;
static uint64_t ds4_addr;
static uint8_t ds4_large, ds4_small;
static int ds4_answer;          /* nonzero: the core refuses (and takes nothing) */
static int h_ds4_rumble(unsigned slot, uint64_t addr, uint8_t large, uint8_t small) {
	ds4_calls++;
	if (ds4_answer) return ds4_answer;
	ds4_player = slot; ds4_addr = addr; ds4_large = large; ds4_small = small;
	return 0;
}
static bool ds4_running(uint8_t large, uint8_t small) { return ds4_player == 1 && ds4_addr == DS4_ADDR && ds4_large == large && ds4_small == small; }
static bool h_modal(void *d) { (void)d; return modal_flag; }
static void h_quit(void *d) { (void)d; quit_requests++; }
static int h_guest_input(unsigned kind, const struct ps5wl_pad_event *e, unsigned count) {
	if (kind != PS5WL_PAD_TOUCHPAD) {
		unsigned slot = kind == PS5WL_PAD_GAMEPAD ? 0 : kind - PS5WL_PAD_GAMEPAD_2 + 1;
		assert(slot < PS5WL_PAD_COUNT && published[slot]);
	}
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
static bool guest_event(unsigned kind, unsigned type, unsigned code, int value) {
	for (unsigned i = 0; i < ngot; i++) if (got[i].kind == kind)
		for (unsigned j = 0; j < got[i].count; j++)
			if (got[i].ev[j].type == type && got[i].ev[j].code == code && got[i].ev[j].value == value)
				return true;
	return false;
}

static void dispatch_until_user_retry(struct wl_event_loop *loop) {
	unsigned queries = foreground_queries;
	for (unsigned i = 0; i < 1250 && foreground_queries == queries; i++)
		assert(wl_event_loop_dispatch(loop, 20) == 0);
	assert(foreground_queries == queries + 1);
}

static void test_input_user(struct wlr_backend *backend) {
	struct wl_event_loop *loop = wl_display_get_event_loop(display);
	foreground_user = -1;
	users[1] = 0xff; users[2] = -1; users[3] = -1;
	struct ps5_input *input = ps5_input_create(backend, display);
	assert(input);
	ps5_input_start(input);
	assert(wl_event_loop_dispatch(loop, 20) == 0);
	assert(keyboard_opens == 1 && mouse_opens == 1 && keyboard_user == 2 && mouse_user == 2);
	ps5_input_destroy(input);

	users[1] = 1;
	input = ps5_input_create(backend, display);
	assert(input);
	ps5_input_start(input);
	unsigned queries = foreground_queries;
	assert(wl_event_loop_dispatch(loop, 20) == 0);
	assert(foreground_queries == queries + 1 && keyboard_opens == 1 && mouse_opens == 1);

	/* Keep both users logged in; only a valid foreground user can resolve this. */
	foreground_user = 1;
	dispatch_until_user_retry(loop);
	assert(keyboard_opens == 2 && mouse_opens == 2 && keyboard_user == 1 && mouse_user == 1);
	ps5_input_destroy(input);

	/* Re-resolve an unopened keyboard after the fallback profile signs out. */
	foreground_user = -1;
	users[1] = -1;
	keyboard_fail_user = 2;
	input = ps5_input_create(backend, display);
	assert(input);
	ps5_input_start(input);
	assert(wl_event_loop_dispatch(loop, 20) == 0);
	assert(keyboard_opens == 3 && mouse_opens == 3 && keyboard_user == 2 && mouse_user == 2);
	users[0] = 1;
	dispatch_until_user_retry(loop);
	assert(keyboard_opens == 4 && mouse_opens == 3 && keyboard_user == 1);
	ps5_input_destroy(input);
	keyboard_fail_user = -1;

	foreground_user = 1;
	users[0] = 2; users[1] = 1;
	users[2] = 3; users[3] = 4;
	puts("input user: sole login fallback, multiple login deferral, foreground recovery, fallback logout retry");
}

/* The system UI went away and came back: the profile, keyboard and mouse are re-established without a restart. */
static void dispatch_until(struct wl_event_loop *loop, bool (*done_)(void), unsigned max) {
	for (unsigned i = 0; i < max && !done_(); i++) assert(wl_event_loop_dispatch(loop, 20) == 0);
	assert(done_());
}
static unsigned want_keyboard_closes, want_keyboard_opens, want_mouse_closes, want_mouse_opens;
static bool keyboard_cycled(void) { return keyboard_closes >= want_keyboard_closes && keyboard_opens >= want_keyboard_opens; }
static bool mouse_cycled(void) { return mouse_closes >= want_mouse_closes && mouse_opens >= want_mouse_opens; }

static void test_input_revalidate(struct wlr_backend *backend) {
	struct wl_event_loop *loop = wl_display_get_event_loop(display);
	foreground_user = 1;
	struct ps5_input *in = ps5_input_create(backend, display);
	assert(in);
	ps5_input_start(in);
	assert(wl_event_loop_dispatch(loop, 20) == 0);
	assert(keyboard_user == 1 && mouse_user == 1);
	unsigned ko = keyboard_opens, mo = mouse_opens, kc = keyboard_closes, mc = mouse_closes, q = foreground_queries;

	/* Same profile, soft request: the foreground profile is re-read, healthy handles are left alone. */
	ps5_input_revalidate(in, "test", false);
	assert(wl_event_loop_dispatch(loop, 20) == 0);
	assert(foreground_queries == q + 1);
	assert(keyboard_opens == ko && mouse_opens == mo && keyboard_closes == kc && mouse_closes == mc);

	/* A different profile is in the foreground: keyboard and mouse follow it. */
	foreground_user = 5;
	ps5_input_revalidate(in, "test", false);
	assert(wl_event_loop_dispatch(loop, 20) == 0);
	assert(keyboard_closes == kc + 1 && mouse_closes == mc + 1);
	assert(keyboard_opens == ko + 1 && mouse_opens == mo + 1 && keyboard_user == 5 && mouse_user == 5);

	/* Hard request (display re-established): handles are reopened under the same profile. */
	ko = keyboard_opens; mo = mouse_opens; kc = keyboard_closes; mc = mouse_closes;
	ps5_input_revalidate(in, "test", true);
	assert(wl_event_loop_dispatch(loop, 20) == 0);
	assert(keyboard_closes == kc + 1 && mouse_closes == mc + 1 && keyboard_opens == ko + 1 && mouse_opens == mo + 1);
	assert(keyboard_user == 5 && mouse_user == 5);

	/* A handle that only ever fails is closed and reopened on its own. */
	ko = keyboard_opens; kc = keyboard_closes;
	keyboard_read_rc = -1;
	want_keyboard_closes = kc + 1; want_keyboard_opens = ko;
	dispatch_until(loop, keyboard_cycled, 2000);
	keyboard_read_rc = 0;
	want_keyboard_opens = ko + 1;
	dispatch_until(loop, keyboard_cycled, 2000);
	mo = mouse_opens; mc = mouse_closes;
	mouse_read_rc = -1;
	want_mouse_closes = mc + 1; want_mouse_opens = mo;
	dispatch_until(loop, mouse_cycled, 2000);
	mouse_read_rc = 0;
	want_mouse_opens = mo + 1;
	dispatch_until(loop, mouse_cycled, 2000);
	ps5_input_destroy(in);
	foreground_user = 1;
	puts("input revalidate: profile re-read, follows a new foreground profile, hard reopen, dead handles reopen themselves");
}

int main(void) {
	display = wl_display_create();
	struct wlr_backend backend; memset(&backend, 0, sizeof(backend));
	wl_signal_init(&backend.events.new_input); wl_signal_init(&backend.events.destroy);
	test_input_user(&backend);
	test_input_revalidate(&backend);
	wl_signal_add(&backend.events.new_input, &l_new_input);
	static const struct ps5_input_hooks hooks = {.quit_request = h_quit, .modal = h_modal, .lane_post = h_guest_input,
		.lane_pad_present = h_guest_present, .lane_pad_rumble = h_guest_rumble, .pad_ds4_rumble = h_ds4_rumble};
	ps5_input_set_hooks(&hooks);
	const unsigned keyboard_opens0 = keyboard_opens, mouse_opens0 = mouse_opens;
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
	assert(keyboard_opens == keyboard_opens0 + 1 && mouse_opens == mouse_opens0 + 1 && keyboard_user == 1 && mouse_user == 1);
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

	/* 6. touchpad as guest device: SDK touch samples -> hooks.lane_post batches equal ps5wl_pad_events. */
	big_app = 77;
	set_guest(true, true); modal_flag = false;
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
	set_guest(true, false);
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

	/* 9. Four logged-in users, four independent input streams, one touchpad.
	 * Player 1 takes the foreground user even though the SDK listed user 2 first. */
	set_guest(true, true);
	reset_script();
	for (unsigned frame = 0; frame < 12; ++frame) {
		st = add_step();
		for (unsigned i = 0; i < 3; i++) {
			st->extra[i] = (struct ps5_pad_data){ .connected = 1,
				.lx = 190 + i, .ly = 128, .rx = 128, .ry = 128,
				.buttons = 0x4000u >> i };
			st->extra[i].touch.fingers = 1;
			st->extra[i].buttons |= PS5WL_PAD_TOUCH_PRESS;
		}
	}
	run_script();
	for (unsigned i = 0; i < PS5WL_PAD_COUNT; i++) {
		assert(pad_open[i + 1] && published[i] && attaches[i] == 1 && detaches[i] == 0);
		assert(lights[i + 1] == 1 && vibration_modes[i + 1] == 1);
		for (unsigned j = 0; j < i; j++) assert(memcmp(&pad_color[i + 1], &pad_color[j + 1], sizeof(pad_color[0])));
	}
	/* each controller is published under its own model; another maker's has none */
	assert(!strcmp(published_name[0], "DualSense Wireless Controller"));
	assert(!strcmp(published_name[1], "DualShock 4 Wireless Controller"));
	assert(!strcmp(published_name[2], "DualSense Edge Wireless Controller"));
	assert(!published_name[3]);
	assert(guest_event(PS5WL_PAD_GAMEPAD_2, 1, 0x130, 1));
	assert(guest_event(PS5WL_PAD_GAMEPAD_2 + 1, 1, 0x131, 1));
	assert(guest_event(PS5WL_PAD_GAMEPAD_2 + 2, 1, 0x133, 1));
	assert(!guest_event(PS5WL_PAD_GAMEPAD_2, 1, 0x131, 1) && !guest_event(PS5WL_PAD_TOUCHPAD, 1, 0x110, 1));
	const struct step attached = *st;
	rumble[1] = (struct ps5wl_pad_rumble){ 0xc000, 0x2800 };
	rumble[3] = (struct ps5wl_pad_rumble){ 0x1000, 0xe000 };
	reset_script();
	for (unsigned i = 0; i < 12; i++) *add_step() = attached;
	run_script();
	/* the DualShock 4 on Bluetooth rumbles through the core, never through the library (whose driver mutes it) */
	assert(ds4_running(0xc0, 0x28) && !motors[2].large_motor && !motors[2].small_motor);
	assert(motors[4].large_motor == 0x10 && motors[4].small_motor == 0xe0);
	assert(!motors[1].large_motor && !motors[3].large_motor);
	/* a change goes out at once; running motors are renewed about every 500 ms and not every poll */
	rumble[1] = (struct ps5wl_pad_rumble){ 0x3000, 0x9000 };
	unsigned calls0 = ds4_calls;
	reset_script();
	for (unsigned i = 0; i < 300; i++) *add_step() = attached;
	run_script();
	assert(ds4_running(0x30, 0x90) && ds4_calls - calls0 >= 2 && ds4_calls - calls0 <= 6 && !motors[2].large_motor);

	reset_script();
	for (unsigned i = 0; i < 8; i++) {
		st = add_step(); *st = attached; st->extra[0].connected = 0;
	}
	run_script();
	assert(!published[1] && detaches[1] == 1 && pad_open[2] && ds4_running(0, 0) && !motors[2].large_motor);   /* stopped */
	assert(motors[4].small_motor == 0xe0 && detaches[3] == 0);
	calls0 = ds4_calls;
	reset_script();
	for (unsigned i = 0; i < 8; i++) *add_step() = attached;
	run_script();
	assert(published[1] && attaches[1] == 2 && lights[2] == 2 && ds4_running(0, 0) && ds4_calls == calls0 && !motors[2].large_motor);
	assert(guest_event(PS5WL_PAD_GAMEPAD_2, 1, 0x130, 1));

	/* a core that cannot (an older one): the library as before */
	rumble[1] = (struct ps5wl_pad_rumble){ 0x2000, 0x1000 };
	ds4_answer = -EINVAL;
	reset_script();
	for (unsigned i = 0; i < 8; i++) *add_step() = attached;
	run_script();
	assert(motors[2].large_motor == 0x20 && motors[2].small_motor == 0x10);
	ds4_answer = 0;
	rumble[1] = (struct ps5wl_pad_rumble){0};
	reset_script();
	for (unsigned i = 0; i < 8; i++) *add_step() = attached;
	run_script();
	assert(!motors[2].large_motor && ds4_running(0, 0));
	/* the next connection asks the core again */
	reset_script();
	for (unsigned i = 0; i < 8; i++) { st = add_step(); *st = attached; st->extra[0].connected = 0; }
	for (unsigned i = 0; i < 8; i++) *add_step() = attached;
	run_script();
	rumble[1] = (struct ps5wl_pad_rumble){ 0x4400, 0x5500 };
	reset_script();
	for (unsigned i = 0; i < 8; i++) *add_step() = attached;
	run_script();
	assert(ds4_running(0x44, 0x55) && !motors[2].large_motor);
	/* not listed by the core yet: asked again at the renewal, never the library */
	ds4_answer = -ENODEV;
	rumble[1] = (struct ps5wl_pad_rumble){ 0x6600, 0x7700 };
	calls0 = ds4_calls;
	reset_script();
	for (unsigned i = 0; i < 200; i++) *add_step() = attached;
	run_script();
	assert(ds4_calls - calls0 >= 2 && ds4_calls - calls0 <= 4 && !motors[2].large_motor);
	ds4_answer = 0;
	reset_script();
	for (unsigned i = 0; i < 200; i++) *add_step() = attached;
	run_script();
	assert(ds4_running(0x66, 0x77));
	rumble[1] = (struct ps5wl_pad_rumble){0};
	reset_script();
	for (unsigned i = 0; i < 8; i++) *add_step() = attached;
	run_script();
	assert(ds4_running(0, 0));
	attaches[1] = 2; detaches[1] = 1;
	lights[2] = 2; vibration_modes[2] = 2;

	/* The system refuses the title the DualShock 4: it stops reporting, then answers the privileged look and is used as before. */
	ds4_refused = true;
	reset_script();
	for (unsigned i = 0; i < 1100; i++) *add_step() = attached;
	run_script();
	assert(published[1] && privileged_reads > 100 && !privileged);
	assert(guest_event(PS5WL_PAD_GAMEPAD_2, 1, 0x130, 1));
	/* The port opens (the core's class change and the permit): the plain path takes over again. */
	ds4_refused = false;
	reset_script();
	for (unsigned i = 0; i < 600; i++) *add_step() = attached;
	run_script();
	privileged_reads = 0;
	reset_script();
	for (unsigned i = 0; i < 100; i++) *add_step() = attached;
	run_script();
	assert(published[1] && privileged_reads == 0);
	attaches[1] = 2; detaches[1] = 1;
	lights[2] = 2; vibration_modes[2] = 2;

	/* A replacement user takes only the vacated slot, not the SDK's new order. */
	users[0] = 4; users[1] = 3; users[2] = 9; users[3] = 1;
	reset_script();
	for (unsigned i = 0; i < 126; i++) *add_step() = attached;
	run_script();
	assert(!pad_open[2] && pad_open[9] && lights[9] == 1 && attaches[1] == 3 && detaches[1] == 2);
	assert(!memcmp(&pad_color[2], &pad_color[9], sizeof(pad_color[0])));
	assert(!strcmp(published_name[1], "Access Controller"));    /* the replacement's name, not the slot's last one */
	assert(attaches[0] == 1 && attaches[2] == 1 && attaches[3] == 1);
	set_guest(true, false);
	reset_script();
	for (unsigned i = 0; i < 3; i++) *add_step() = attached;
	run_script();
	assert(published[1] && published[3] && !motors[4].large_motor && !motors[4].small_motor);
	puts("gamepads: four independent input / LED / FF routes, reconnect, logout/replacement and focus mute");

	/* the app quits while the DualShock 4 rumbles: its stop goes out as the input closes */
	users[2] = 2;                       /* user 9 logs out; the DualShock 4's user takes player 2's seat again */
	set_guest(true, true);
	reset_script();
	for (unsigned i = 0; i < 300; i++) *add_step() = attached;
	run_script();
	assert(pad_open[2] && published[1]);
	rumble[1] = (struct ps5wl_pad_rumble){ 0xff00, 0xff00 };
	reset_script();
	for (unsigned i = 0; i < 8; i++) *add_step() = attached;
	run_script();
	assert(ds4_running(0xff, 0xff) && !motors[2].large_motor);

	wl_list_remove(&l_pad_key.link);
	wl_list_remove(&l_motion.link); wl_list_remove(&l_button.link); wl_list_remove(&l_axis.link);
	wl_list_remove(&pad_l_motion.link); wl_list_remove(&pad_l_button.link); wl_list_remove(&pad_l_axis.link);
	ps5_input_destroy(input);
	assert(ds4_running(0, 0));
	puts("DualShock 4 rumble: through the core (start, change, renewal, stop at disconnect and at exit), the library only for a core that cannot");
	puts("INPUT_PATH_HOST PASS");
	return 0;
}
