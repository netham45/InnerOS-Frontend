/* The PS5 input path with the reader thread (PS5WL_INPUT_THREAD=1, the console build) over a fake SDK whose calls can block.
 * R19 lost presentation for >3 s inside sceMouseRead/scePadReadState on the main loop; here a blocked SDK call must not stall
 * the compositor loop, and nothing may be lost or invented around it.  Asserts:
 *  - a 900 ms blocked sceMouseRead: the loop's own 4 ms timer keeps ticking (>= 150 ticks meanwhile)
 *  - all motion is delivered exactly once after the SDK unblocks: total == sum of the SDK deltas, over a random walk
 *  - a keyboard key held then released yields exactly one press and one release
 *  - the guest lane: while the guest owns the mouse and the keyboard, their input reaches the guest (hooks.lane_post) from the reader
 *    thread within a few polls although the compositor loop is stalled for 400 ms, and none of it reaches the compositor; the
 *    compositor's key chords are handed to the loop, never posted; a route change releases the guest's keys before it returns
 *  - the input thread asks for real-time priority and keeps what the kernel grants
 *  - shutdown with a stuck SDK call neither hangs nor frees memory under the reader (destroy returns within ~1.5 s). */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/interfaces/wlr_pointer.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_pointer.h>
#include "ps5.h"
#include "pad_events.h"
#include "guest_lane.h"

static int test_policy, test_priority, priority_reads, priority_sets;
static int test_getschedparam(pthread_t self, int *policy, struct sched_param *param) {
	(void)self;
	priority_reads++;
	*policy = test_policy;
	param->sched_priority = test_priority;
	return 0;
}
static int set_refuse_below;                /* > 0: a priority numerically below this is refused (a kernel that will not go real-time) */
static int test_setschedparam(pthread_t self, int policy, const struct sched_param *param) {
	(void)self;
	priority_sets++;
	if (param->sched_priority < set_refuse_below) return EPERM;
	test_policy = policy;
	test_priority = param->sched_priority;
	return 0;
}
#define pthread_getschedparam test_getschedparam
#define pthread_setschedparam test_setschedparam
#include "thread_priority.h"
#undef pthread_setschedparam
#undef pthread_getschedparam

static void test_priority_floor(void) {
	test_policy = SCHED_FIFO;
	test_priority = 700;
	ps5_ui_thread_priority("test");
	assert(priority_reads == 1 && priority_sets == 0);
	test_policy = SCHED_RR;
	test_priority = 705;
	ps5_ui_thread_priority("test");
	assert(priority_reads == 2 && priority_sets == 0);
	test_policy = SCHED_FIFO;
	test_priority = 740;
	ps5_ui_thread_priority("test");
	assert(priority_reads == 4 && priority_sets == 1 && test_policy == SCHED_RR && test_priority == 705);
	test_policy = SCHED_OTHER;
	test_priority = 740;
	ps5_ui_thread_priority("test");
	assert(priority_reads == 5 && priority_sets == 1);
}

static void test_rt_priority(void) {
	priority_sets = 0; set_refuse_below = 0;
	test_policy = SCHED_FIFO; test_priority = 700;
	ps5_rt_thread_priority("test");
	assert(priority_sets == 1 && test_policy == SCHED_FIFO && test_priority == 680);
	priority_sets = 0;                                  /* already real-time: left alone */
	ps5_rt_thread_priority("test");
	assert(priority_sets == 0 && test_priority == 680);
	test_priority = 700; set_refuse_below = 695; priority_sets = 0;     /* refuses 680 and 690: keeps the best it grants */
	ps5_rt_thread_priority("test");
	assert(priority_sets == 3 && test_priority == 699);
	test_priority = 700; set_refuse_below = 800; priority_sets = 0;     /* refuses everything: the thread stays where it was */
	ps5_rt_thread_priority("test");
	assert(priority_sets == 3 && test_priority == 700);
	set_refuse_below = 0;
	puts("rt priority: FIFO 680 first, the best granted step otherwise, untouched when refused or already real-time");
}

/* The display thread (690 first), the wlroots / render-wait / session threads (699: just ahead of the 700 band of gpud and Mesa), against the same fake kernel. */
static void test_thread_ladders(void) {
	set_refuse_below = 0; test_policy = SCHED_FIFO;
	test_priority = 700; priority_sets = 0;
	ps5_display_thread_priority("test");
	assert(priority_sets == 1 && test_priority == 690);
	priority_sets = 0; test_priority = 680;                  /* the input thread's class is never worsened */
	ps5_display_thread_priority("test");
	assert(priority_sets == 0 && test_priority == 680);
	test_priority = 700; set_refuse_below = 695; priority_sets = 0;   /* 690 refused, 695 granted */
	ps5_display_thread_priority("test");
	assert(priority_sets == 2 && test_priority == 695);
	test_priority = 700; set_refuse_below = 0; priority_sets = 0;
	ps5_ahead_of_workers_priority("test");
	assert(priority_sets == 1 && test_priority == 699);
	priority_sets = 0; test_priority = 690;                  /* already better than the workers' band: untouched */
	ps5_ahead_of_workers_priority("test");
	assert(priority_sets == 0 && test_priority == 690);
	test_priority = 700; set_refuse_below = 800; priority_sets = 0;   /* a refusal leaves the thread where it was */
	ps5_ahead_of_workers_priority("test");
	assert(priority_sets == 1 && test_priority == 700);
	set_refuse_below = 0;
	puts("thread priorities: display 690 (then 695, 699), wlroots/render-wait/session 699; never worsened, a refusal leaves the thread alone");
}

void ps5log(const char *fmt, ...) { (void)fmt; }
struct ps5_safety_marker ps5_safety_marker_enter(const char *phase) { return (struct ps5_safety_marker){phase, 0}; }
void ps5_safety_marker_leave(struct ps5_safety_marker previous) { (void)previous; }
int ps5_safety_thread_stack(unsigned slot) { (void)slot; return 0; }
uint64_t ps5_guest_clock_from_host_ns(uint64_t ns) { return ns; }
int ps5_power_activity(void) { return 0; }
void ps5_profile_input_event(uint32_t event_ms) { (void)event_ms; }
int sceSystemServiceGetAppIdOfRunningBigApp(void) { return 77; }
int sceKernelGetAppInfo(pid_t pid, struct ps5_app_info *info) { (void)pid; info->app_id = 77; return 0; }
int sceUserServiceInitialize(void *p) { (void)p; return 0; }
int sceUserServiceGetForegroundUser(int *u) { *u = 1; return 0; }
int sceUserServiceGetLoginUserIdList(int ids[4]) { ids[0] = 1; return 0; }
int sceKeyboardInit(void) { return 0; }
int sceKeyboardOpen(int a, int b, int c, void *d) { (void)a; (void)b; (void)c; (void)d; return 3; }
int sceKeyboardClose(int h) { (void)h; return 0; }
int sceMouseInit(void) { return 0; }
int sceMouseOpen(int a, int b, int c, void *d) { (void)a; (void)b; (void)c; (void)d; return 4; }
int sceMouseClose(int h) { (void)h; return 0; }
int scePadInit(void) { return 0; }
int scePadOpen(int a, int b, int c, void *d) { (void)a; (void)b; (void)c; (void)d; return 5; }
int scePadClose(int h) { (void)h; return 0; }
int scePadReadState(int h, struct ps5_pad_data *pad) { (void)h; memset(pad, 0, sizeof(*pad)); pad->connected = 1; pad->lx = pad->ly = pad->rx = pad->ry = 128; return 0; }
int scePadSetLightBar(int h, const struct ps5_pad_color *c) { (void)h; (void)c; return 0; }
int scePadSetVibrationMode(int h, int mode) { (void)h; (void)mode; return 0; }
int scePadSetVibration(int h, const struct ps5_pad_vibration *v) { (void)h; (void)v; return 0; }

static atomic_int mouse_block_ms;           /* >0: the next sceMouseRead sleeps this long (a stuck Sony call) */
static atomic_int mouse_hang;               /* 1: sceMouseRead never returns (until process exit) */
static pthread_mutex_t feed_mu = PTHREAD_MUTEX_INITIALIZER;
static int feed_dx, feed_dy;                /* queued SDK delta, handed out by the next sceMouseRead */
static long long sdk_sum_x, sdk_sum_y;
static pthread_mutex_t kb_mu = PTHREAD_MUTEX_INITIALIZER;
static uint16_t kb_usage[16]; static int kb_count; static uint32_t kb_mods;      /* the HID keys / modifier bits held in the SDK's view */

int sceMouseRead(int h, void *records, int max) {
	(void)h; (void)max;
	int block = atomic_exchange(&mouse_block_ms, 0);
	if (block) usleep((useconds_t)block * 1000);
	while (atomic_load(&mouse_hang)) usleep(100000);
	pthread_mutex_lock(&feed_mu);
	int dx = feed_dx, dy = feed_dy;
	feed_dx = feed_dy = 0;
	pthread_mutex_unlock(&feed_mu);
	if (!dx && !dy) return 0;
	unsigned char *r = records;
	memset(r, 0, 40);
	static uint64_t ts = 1;
	ts++;
	memcpy(r, &ts, 8);
	r[8] = 1;
	memcpy(r + 16, &dx, 4); memcpy(r + 20, &dy, 4);
	return 1;
}
int sceKeyboardReadState(int h, void *s) {
	(void)h;
	unsigned char *st = s;
	memset(st, 0, 96);
	st[16] = 1;                              /* a valid sample */
	pthread_mutex_lock(&kb_mu);
	memcpy(st + 20, &kb_count, 4);
	memcpy(st + 28, &kb_mods, 4);
	memcpy(st + 32, kb_usage, sizeof(kb_usage));
	pthread_mutex_unlock(&kb_mu);
	return 0;
}
static void kb_set(const uint16_t *usages, int n, uint32_t mods) {
	pthread_mutex_lock(&kb_mu);
	memset(kb_usage, 0, sizeof(kb_usage));
	if (n) memcpy(kb_usage, usages, (size_t)n * sizeof(*usages));
	kb_count = n; kb_mods = mods;
	pthread_mutex_unlock(&kb_mu);
}
static void feed(int dx, int dy) {
	pthread_mutex_lock(&feed_mu);
	feed_dx += dx; feed_dy += dy; sdk_sum_x += dx; sdk_sum_y += dy;
	pthread_mutex_unlock(&feed_mu);
}

static double got_x, got_y; static unsigned motions, presses, releases;
static void on_motion(struct wl_listener *l, void *d) { (void)l; struct wlr_pointer_motion_event *e = d; got_x += e->delta_x; got_y += e->delta_y; motions++; }
static void on_key(struct wl_listener *l, void *d) { (void)l; struct wlr_keyboard_key_event *e = d; if (e->keycode == 30) { if (e->state == WL_KEYBOARD_KEY_STATE_PRESSED) presses++; else releases++; } }
static struct wl_listener l_motion = {.notify = on_motion}, l_key = {.notify = on_key};
static void on_new_input(struct wl_listener *l, void *d) {
	(void)l; struct wlr_input_device *dev = d;
	if (dev->type == WLR_INPUT_DEVICE_POINTER && !strcmp(dev->name, "PS5 USB/Bluetooth mouse"))
		wl_signal_add(&wlr_pointer_from_input_device(dev)->events.motion, &l_motion);
	if (dev->type == WLR_INPUT_DEVICE_KEYBOARD && !strcmp(dev->name, "PS5 USB/Bluetooth keyboard"))
		wl_signal_add(&wlr_keyboard_from_input_device(dev)->events.key, &l_key);
}
static struct wl_listener l_new_input = {.notify = on_new_input};

static unsigned ticks;
static struct wl_event_source *tick_src;
static int on_tick(void *d) { (void)d; ticks++; wl_event_source_timer_update(tick_src, 4); return 0; }
static long long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
static void run_loop_ms(struct wl_display *display, int ms) {
	struct wl_event_loop *loop = wl_display_get_event_loop(display);
	long long end = now_ms() + ms;
	while (now_ms() < end) wl_event_loop_dispatch(loop, 5);
}

/* ---- the guest lane ---- */
struct lane_post { unsigned kind, n; struct ps5wl_pad_event ev[8]; long long at_ms; pthread_t thread; };
static struct lane_post lane_posts[4096]; static unsigned nlane;
static pthread_mutex_t lane_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_t main_thread;
static unsigned key_actions;
static atomic_uint quit_directs;
static pthread_t quit_direct_thread;
static void h_quit_direct(void *d) { (void)d; quit_direct_thread = pthread_self(); atomic_fetch_add(&quit_directs, 1); }
static int h_lane_post(unsigned kind, const struct ps5wl_pad_event *ev, unsigned n) {
	pthread_mutex_lock(&lane_mu);
	assert(nlane < 4096 && n >= 1 && n <= 8);
	lane_posts[nlane] = (struct lane_post){ .kind = kind, .n = n, .at_ms = now_ms(), .thread = pthread_self() };
	memcpy(lane_posts[nlane].ev, ev, n * sizeof(*ev));
	nlane++;
	pthread_mutex_unlock(&lane_mu);
	return 0;
}
static int h_lane_present(unsigned slot, bool connected) { (void)slot; (void)connected; return 0; }
static int h_lane_rumble(struct ps5wl_pad_rumble *r) { memset(r, 0, sizeof(*r) * PS5WL_PAD_COUNT); return 0; }
static void h_key_action(void *d, unsigned chords) {
	(void)d;
	assert(pthread_equal(pthread_self(), main_thread));      /* compositor actions run on the compositor loop, never on the input thread */
	key_actions |= chords;
}
/* How many posts (to `kind`) carry the event, and when the first did. */
static unsigned lane_count(unsigned kind, unsigned type, unsigned code, int value, long long *first_ms) {
	unsigned n = 0;
	pthread_mutex_lock(&lane_mu);
	for (unsigned i = 0; i < nlane; i++) if (lane_posts[i].kind == kind)
		for (unsigned j = 0; j < lane_posts[i].n; j++)
			if (lane_posts[i].ev[j].type == type && lane_posts[i].ev[j].code == code && lane_posts[i].ev[j].value == value) {
				if (!n && first_ms) *first_ms = lane_posts[i].at_ms;
				n++;
			}
	pthread_mutex_unlock(&lane_mu);
	return n;
}
static uint64_t now_ns(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
/* Wait for the input thread alone: the compositor loop is NOT dispatched meanwhile. */
static bool lane_wait(unsigned kind, unsigned type, unsigned code, int value, unsigned want, int timeout_ms) {
	for (int i = 0; i < timeout_ms; i++) {
		if (lane_count(kind, type, code, value, NULL) >= want) return true;
		usleep(1000);
	}
	return false;
}
static void lane_reset(void) { pthread_mutex_lock(&lane_mu); nlane = 0; pthread_mutex_unlock(&lane_mu); key_actions = 0; }
static bool lane_all_off_main_thread(void) {
	bool ok = true;
	pthread_mutex_lock(&lane_mu);
	for (unsigned i = 0; i < nlane; i++) ok &= !pthread_equal(lane_posts[i].thread, main_thread);
	pthread_mutex_unlock(&lane_mu);
	return ok;
}
#define EV_KEY 1
#define EV_REL 2
#define KEY_BACKSPACE_HID 42
#define KEY_TAB_HID 43

static void test_lane(struct wl_display *display) {
	struct ps5_input_route route = { .running = true, .pointer = true, .keyboard = true, .pad = true, .toplevels = 2 };
	long long t, t0;

	lane_reset();
	motions = presses = releases = 0; got_x = got_y = 0;
	ps5_input_set_route(&route);

	/* The compositor loop is stalled (a render, a flip wait, the GPU server's lock): nothing dispatches for 400 ms.  The guest's mouse and
	 * keyboard are served by the input thread alone, within a few 4 ms polls. */
	t0 = now_ms();
	feed(7, -3);
	assert(lane_wait(PS5WL_PAD_MOUSE, EV_REL, 0, 7, 1, 200) && lane_count(PS5WL_PAD_MOUSE, EV_REL, 1, -3, &t) == 1);
	assert(lane_count(PS5WL_PAD_MOUSE, EV_REL, 0, 7, &t) == 1 && t - t0 < 100);
	const long long mouse_ms = t - t0;
	t0 = now_ms();
	kb_set((const uint16_t[]){ 4 }, 1, 0);                       /* 'a' down */
	assert(lane_wait(PS5WL_PAD_KEYBOARD, EV_KEY, 30, 1, 1, 200));
	lane_count(PS5WL_PAD_KEYBOARD, EV_KEY, 30, 1, &t);
	assert(t - t0 < 100);
	const long long key_ms = t - t0;
	kb_set(NULL, 0, 0);                                          /* 'a' up */
	assert(lane_wait(PS5WL_PAD_KEYBOARD, EV_KEY, 30, 0, 1, 200));
	usleep(400000);                                              /* the loop is still stalled */
	assert(lane_all_off_main_thread());
	/* ... and the compositor saw none of it */
	run_loop_ms(display, 60);
	assert(motions == 0 && presses == 0 && releases == 0 && got_x == 0 && got_y == 0);
	printf("guest lane: mouse in %lld ms, key in %lld ms with the compositor loop stalled 400 ms; the compositor saw nothing of it\n", mouse_ms, key_ms);

	/* The compositor's chords are taken from the guest and handed to the loop: Ctrl+Alt+Backspace (the Quit prompt) */
	lane_reset();
	kb_set((const uint16_t[]){ KEY_BACKSPACE_HID }, 1, 0x1 | 0x4);          /* LCtrl | LAlt */
	assert(lane_wait(PS5WL_PAD_KEYBOARD, EV_KEY, 56, 1, 1, 200));          /* the modifiers are the guest's like any key */
	usleep(60000);
	run_loop_ms(display, 60);
	assert(key_actions == PS5WL_LANE_CHORD_QUIT);
	assert(lane_count(PS5WL_PAD_KEYBOARD, EV_KEY, 14, 1, NULL) == 0);      /* Backspace itself never reaches the guest */
	kb_set(NULL, 0, 0);
	assert(lane_wait(PS5WL_PAD_KEYBOARD, EV_KEY, 56, 0, 1, 200));
	usleep(60000);
	assert(lane_count(PS5WL_PAD_KEYBOARD, EV_KEY, 14, 0, NULL) == 0);      /* ... nor its release */
	/* Logo+Tab cycles the compositor's toplevels (two of them) */
	lane_reset();
	kb_set((const uint16_t[]){ KEY_TAB_HID }, 1, 0x8);                      /* LGui */
	usleep(80000);
	run_loop_ms(display, 60);
	assert(key_actions == PS5WL_LANE_CHORD_CYCLE && lane_count(PS5WL_PAD_KEYBOARD, EV_KEY, 15, 1, NULL) == 0);
	kb_set(NULL, 0, 0);
	usleep(80000);
	puts("guest lane: Ctrl+Alt+Backspace and Logo+Tab are handed to the compositor loop, the keys themselves never to the guest");
	assert(atomic_load(&quit_directs) == 0);                                /* the loop answered both chords: no direct quit */

	/* The loop is stuck (a GPU call) when the quit chord is pressed: after 1.5 s the input thread asks the session thread to quit by itself */
	lane_reset();
	kb_set((const uint16_t[]){ KEY_BACKSPACE_HID }, 1, 0x1 | 0x4);
	usleep(1200000);
	assert(atomic_load(&quit_directs) == 0);                                /* not before the grace */
	usleep(600000);                                                         /* the compositor loop is NOT dispatched meanwhile */
	assert(atomic_load(&quit_directs) == 1 && !pthread_equal(quit_direct_thread, main_thread));
	kb_set(NULL, 0, 0);
	usleep(80000);
	run_loop_ms(display, 60);
	puts("guest lane: a quit chord the stalled loop never applied quits through the hook on the input thread after 1.5 s");

	/* The route is published without waiting for the input thread (the loop must never block on lane_mu); the input thread applies it before it
	 * samples again, so the guest's key is released within a poll or two and no event of the old owner follows the release */
	lane_reset();
	kb_set((const uint16_t[]){ 4 }, 1, 0);
	assert(lane_wait(PS5WL_PAD_KEYBOARD, EV_KEY, 30, 1, 1, 200));
	route.keyboard = false;
	const uint64_t publish_start = now_ns();
	ps5_input_set_route(&route);
	assert(now_ns() - publish_start < 2000000ull);                          /* the publisher never waits for the reader */
	assert(lane_wait(PS5WL_PAD_KEYBOARD, EV_KEY, 30, 0, 1, 100));          /* released in the guest at the reader's next poll */
	usleep(40000);
	assert(lane_count(PS5WL_PAD_KEYBOARD, EV_KEY, 30, 1, NULL) == 1);      /* no second press: the key is held, the guest is gone */
	kb_set(NULL, 0, 0);
	run_loop_ms(display, 60);
	/* the pointer goes back to the compositor loop too */
	route.pointer = false;
	ps5_input_set_route(&route);
	got_x = got_y = 0; motions = 0;
	feed(3, 4);
	run_loop_ms(display, 100);
	assert(got_x == 3 && got_y == 4 && motions == 1);
	puts("guest lane: leaving the guest releases its keys at once; the mouse returns to the compositor loop");

	route = (struct ps5_input_route){0};
	ps5_input_set_route(&route);
}

int main(void) {
	main_thread = pthread_self();
	test_priority_floor();
	test_rt_priority();
	test_thread_ladders();
	struct wl_display *display = wl_display_create();
	struct wlr_backend backend; memset(&backend, 0, sizeof(backend));
	wl_signal_init(&backend.events.new_input); wl_signal_init(&backend.events.destroy);
	wl_signal_add(&backend.events.new_input, &l_new_input);
	static const struct ps5_input_hooks hooks = { .key_action = h_key_action, .quit_direct = h_quit_direct, .lane_post = h_lane_post,
		.lane_pad_present = h_lane_present, .lane_pad_rumble = h_lane_rumble };
	ps5_input_set_hooks(&hooks);
	struct ps5_input *input = ps5_input_create(&backend, display);
	assert(input);
	struct wl_event_loop *loop = wl_display_get_event_loop(display);
	struct pollfd pfd = {wl_event_loop_get_fd(loop), POLLIN, 0};
	feed(7, -3);
	ps5_input_start(input);
	/* No poll timer: the SDK sample itself makes the loop readable. A
	 * frame that gets there first consumes the same snapshot, exactly once. */
	assert(poll(&pfd, 1, 1000) == 1 && (pfd.revents & POLLIN));
	ps5_input_dispatch_pending(input);
	assert(got_x == 7 && got_y == -3 && motions == 1);
	assert(wl_event_loop_dispatch(loop, 0) == 0);
	assert(got_x == 7 && got_y == -3 && motions == 1);
	feed(2, 5);
	run_loop_ms(display, 100);
	assert(got_x == 9 && got_y == 2 && motions == 2);
	got_x = got_y = 0;

	tick_src = wl_event_loop_add_timer(loop, on_tick, NULL);
	wl_event_source_timer_update(tick_src, 4);
	run_loop_ms(display, 100);

	/* 1. a blocked SDK call must not stall the loop */
	unsigned before = ticks;
	atomic_store(&mouse_block_ms, 900);
	feed(11, -4);
	run_loop_ms(display, 1000);
	assert(ticks - before >= 150);          /* a 4 ms timer over 1 s while the reader sat in the SDK */
	assert(got_x == 11 && got_y == -4);     /* ... and the blocked sample was delivered once it returned */
	printf("blocked sceMouseRead 900 ms: loop ticked %u times meanwhile; the sample arrived afterwards\n", ticks - before);

	/* 2. random walk, fed from this thread while the reader samples concurrently: nothing lost, nothing invented */
	srand(777);
	got_x = got_y = 0; sdk_sum_x = sdk_sum_y = 0;
	for (unsigned i = 0; i < 600; i++) {
		feed(rand() % 41 - 20, rand() % 41 - 20);
		run_loop_ms(display, 1 + rand() % 7);
	}
	run_loop_ms(display, 100);
	assert((long long)got_x == sdk_sum_x && (long long)got_y == sdk_sum_y);
	printf("600 concurrent SDK samples: motion total (%lld,%lld) == SDK sum\n", sdk_sum_x, sdk_sum_y);

	/* 3. a held key: one press, one release */
	kb_set((const uint16_t[]){ 4 }, 1, 0);
	run_loop_ms(display, 100);
	kb_set(NULL, 0, 0);
	run_loop_ms(display, 100);
	assert(presses == 1 && releases == 1);
	puts("keyboard: one press, one release");

	/* 3b. the guest lane, in thread mode */
	test_lane(display);

	/* 4. shutdown with the SDK stuck: destroy returns, bounded */
	atomic_store(&mouse_hang, 1);
	run_loop_ms(display, 100);
	long long t0 = now_ms();
	ps5_input_destroy(input);
	long long took = now_ms() - t0;
	assert(took < 2500);
	printf("destroy with a hung SDK call returned in %lld ms\n", took);
	puts("INPUT_THREAD_HOST PASS");
	return 0;
}
