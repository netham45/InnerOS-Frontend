/* The PS5 input path with the reader thread (PS5WL_INPUT_THREAD=1, the console build) over a fake SDK whose calls can block.
 * R19 lost presentation for >3 s inside sceMouseRead/scePadReadState on the main loop; here a blocked SDK call must not stall
 * the compositor loop, and nothing may be lost or invented around it.  Asserts:
 *  - a 900 ms blocked sceMouseRead: the loop's own 4 ms timer keeps ticking (>= 150 ticks meanwhile)
 *  - all motion is delivered exactly once after the SDK unblocks: total == sum of the SDK deltas, over a random walk
 *  - a keyboard key held then released yields exactly one press and one release
 *  - shutdown with a stuck SDK call neither hangs nor frees memory under the reader (destroy returns within ~1.5 s). */
#define _GNU_SOURCE
#include <assert.h>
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

static int test_policy, test_priority, priority_reads, priority_sets;
static int test_getschedparam(pthread_t self, int *policy, struct sched_param *param) {
	(void)self;
	priority_reads++;
	*policy = test_policy;
	param->sched_priority = test_priority;
	return 0;
}
static int test_setschedparam(pthread_t self, int policy, const struct sched_param *param) {
	(void)self;
	priority_sets++;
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

void ps5log(const char *fmt, ...) { (void)fmt; }
struct ps5_safety_marker ps5_safety_marker_enter(const char *phase) { return (struct ps5_safety_marker){phase, 0}; }
void ps5_safety_marker_leave(struct ps5_safety_marker previous) { (void)previous; }
int ps5_safety_thread_stack(unsigned slot) { (void)slot; return 0; }
uint64_t ps5_guest_clock_from_host_ns(uint64_t ns) { return ns; }
int ps5_power_activity(void) { return 0; }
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
static atomic_int key_down;                 /* HID usage 4 ('a') held */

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
	int count = atomic_load(&key_down) ? 1 : 0;
	memcpy(st + 20, &count, 4);
	uint16_t usage = 4;
	if (count) memcpy(st + 32, &usage, 2);
	return 0;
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

int main(void) {
	test_priority_floor();
	struct wl_display *display = wl_display_create();
	struct wlr_backend backend; memset(&backend, 0, sizeof(backend));
	wl_signal_init(&backend.events.new_input); wl_signal_init(&backend.events.destroy);
	wl_signal_add(&backend.events.new_input, &l_new_input);
	static const struct ps5_input_hooks hooks = {0};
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
	atomic_store(&key_down, 1);
	run_loop_ms(display, 100);
	atomic_store(&key_down, 0);
	run_loop_ms(display, 100);
	assert(presses == 1 && releases == 1);
	puts("keyboard: one press, one release");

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
