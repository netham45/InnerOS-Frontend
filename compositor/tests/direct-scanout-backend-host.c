/* Direct scanout through the real PS5 backend: backend.c, zc_scanout.c, the display thread and the render worker, a real wlroots scene and Vulkan renderer (lavapipe is only
 * the host driver), a real ps5_zc_scanout client, and a fake VideoOut that enforces the SDK's rules (a set is registered once, slots are not shared, one flip in flight)
 * and whose vblank the test controls.  What it proves: which buffer is flipped, when the guest is told `done` relative to the flip, what stays mapped while on screen, the
 * transitions between direct and composited, and what is composited instead.  What only the console can prove: that VideoOut shows a RADV guest image correctly.
 * Build/run: compositor/tests/direct-scanout-backend-host.py. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <drm_fourcc.h>
#include <vulkan/vulkan.h>
#include <wayland-client.h>
#include <wayland-server-core.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/color.h>
#include <wlr/render/vulkan.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>
#include <ps5wl_vulkan.h>
#include "ps5-zc-scanout-client-protocol.h"
#include "ps5wl_gpud.h"
#include "ps5.h"
#include "direct_scanout.h"
#include "zc_scanout.h"
#include "zc_desc.h"
#include "video_mode.h"
#include "tiling.h"

#define W 1920u
#define H 1080u
/* The guest image's memory as the PS5 RADV allocates it: rounded to 2 MiB, the size of the compositor's own scanout buffers. */
#define EXTENT ((size_t)10u << 20)
/* The display's mode: the guest's size, or larger. */
static unsigned display_height = H;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

static void sleep_ms(unsigned ms) { struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000 }; nanosleep(&t, NULL); }

/* ---- log ---- */
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static char log_text[1 << 20];
static size_t log_len;
static void log_add(const char *fmt, va_list ap) {
	char line[1024];
	vsnprintf(line, sizeof(line), fmt, ap);
	pthread_mutex_lock(&log_lock);
	const size_t n = strlen(line);
	if (log_len + n + 2 < sizeof(log_text)) { memcpy(log_text + log_len, line, n); log_len += n; log_text[log_len++] = '\n'; }
	pthread_mutex_unlock(&log_lock);
	fprintf(stderr, "ps5log: %s\n", line);
}
void ps5log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); log_add(fmt, ap); va_end(ap); }
static bool logged(const char *needle) {
	pthread_mutex_lock(&log_lock);
	const bool hit = strstr(log_text, needle) != NULL;
	pthread_mutex_unlock(&log_lock);
	return hit;
}
static void log_clear(void) { pthread_mutex_lock(&log_lock); memset(log_text, 0, sizeof(log_text)); log_len = 0; pthread_mutex_unlock(&log_lock); }

/* ---- fake VideoOut and direct memory ---- */
static struct {
	pthread_mutex_t mu;
	pthread_cond_t cv;
	void *slot[PS5_VO_SLOTS];
	int set_of[PS5_VO_SLOTS];
	bool set[PS5_VO_SETS];
	uint64_t attr_format[PS5_VO_SETS];
	uint32_t width[PS5_VO_SETS];
	int pending;                    /* slot of the submitted flip, -1 none */
	int displayed;                  /* slot on screen, -1 none */
	unsigned events;                /* completed flips the waiter has not taken */
	unsigned flips;
} vo = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER, .pending = -1, .displayed = -1 };

#define MAX_UNMAPPED 16
static void *unmapped[MAX_UNMAPPED];
static unsigned unmapped_n;

int64_t sceKernelGetDirectMemorySize(void) { return 1ll << 32; }
int sceKernelAvailableDirectMemorySize(int64_t a, int64_t b, size_t c, int64_t *start, size_t *bytes) { (void)a; (void)b; (void)c; *start = 0; *bytes = 1u << 30; return 0; }
int sceKernelAllocateDirectMemory(int64_t a, int64_t b, size_t bytes, size_t align, int type, int64_t *physical) {
	(void)a; (void)b; (void)type;
	void *p = NULL;
	if (posix_memalign(&p, align, bytes)) return -1;
	*physical = (int64_t)(intptr_t)p;
	return 0;
}
/* Physical addresses are the host pointers themselves. */
int sceKernelMapDirectMemory(void **address, size_t bytes, int prot, int flags, intptr_t physical, size_t align) {
	(void)bytes; (void)prot; (void)flags; (void)align;
	*address = (void *)physical;
	return 0;
}
int sceKernelReleaseDirectMemory(intptr_t a, size_t b) { (void)a; (void)b; return 0; }
int sceKernelMunmap(void *a, size_t n) {
	(void)n;
	pthread_mutex_lock(&vo.mu);
	for (unsigned s = 0; s < PS5_VO_SLOTS; s++)
		CHECK(vo.slot[s] != a);         /* never unmapped while VideoOut knows the address */
	if (unmapped_n < MAX_UNMAPPED) unmapped[unmapped_n++] = a;
	pthread_mutex_unlock(&vo.mu);
	return 0;
}
int sceKernelCreateEqueue(struct kevent **q, const char *name) { (void)name; *q = (struct kevent *)&vo; return 0; }
int sceKernelDeleteEqueue(struct kevent *q) { (void)q; return 0; }
int sceKernelWaitEqueue(struct kevent *q, struct kevent *events, int n, int *count, unsigned *timeout_us) {
	(void)q; (void)events; (void)n;
	struct timespec until;
	clock_gettime(CLOCK_REALTIME, &until);
	until.tv_nsec += (long)*timeout_us * 1000;
	while (until.tv_nsec >= 1000000000) { until.tv_nsec -= 1000000000; until.tv_sec++; }
	pthread_mutex_lock(&vo.mu);
	while (!vo.events && pthread_cond_timedwait(&vo.cv, &vo.mu, &until) == 0) {}
	*count = vo.events ? 1 : 0;
	if (vo.events) vo.events--;
	pthread_mutex_unlock(&vo.mu);
	return 0;
}
static int fail_flips;
int sceVideoOutOpen(int a, int b, int c, const void *d) { (void)a; (void)b; (void)c; (void)d; return 1; }
int sceVideoOutClose(int v) { (void)v; return 0; }
/* Closing the handle drops its registrations and the flip in flight. */
static void close_handle(void) {
	pthread_mutex_lock(&vo.mu);
	memset(vo.slot, 0, sizeof(vo.slot));
	memset(vo.set, 0, sizeof(vo.set));
	vo.pending = vo.displayed = -1;
	pthread_mutex_unlock(&vo.mu);
}
int sceVideoOutGetResolutionStatus(int v, struct ps5_video_resolution_status *s) {
	(void)v;
	*s = (struct ps5_video_resolution_status){ .full_width = display_height * 16 / 9, .full_height = display_height };
	return 0;
}
int sceVideoOutAddFlipEvent(struct kevent *q, int v, void *u) { (void)q; (void)v; (void)u; return 0; }
int sceVideoOutSetFlipRate(int v, int r) { (void)v; (void)r; return 0; }
int sceVideoOutGetFlipStatus(int v, void *status) { (void)v; memset(status, 0, 128); return 0; }
int sceVideoOutGetHdmiRawEdid_(void *edid, size_t size) { (void)edid; (void)size; return -1; }
/* The display takes 119.88 Hz once has_120 is set. */
static atomic_bool has_120;
static bool is_120;
int sceVideoOutIsOutputSupported(int v, uint64_t mode, const void *options, void *r0, uint64_t r1) {
	(void)v;
	CHECK(!options && !r0 && !r1);
	return mode == PS5_OUTPUT_MODE_DEFAULT || (mode == PS5_OUTPUT_MODE_119_88 && atomic_load(&has_120));
}
int sceVideoOutConfigureOutput(int v, uint64_t mode, const void *options, void *r0, uint64_t r1) {
	CHECK(sceVideoOutIsOutputSupported(v, mode, options, r0, r1) == 1);
	is_120 = mode == PS5_OUTPUT_MODE_119_88;
	return 0;
}
int sceVideoOutGetOutputStatus(int v, struct ps5_video_output_status *s) { (void)v; (void)s; return -1; }
int sceVideoOutWaitVblank(int v) { (void)v; const struct timespec t = { 0, is_120 ? 8341675 : 16683350 }; return nanosleep(&t, NULL); }
void sceVideoOutSetBufferAttribute2(struct ps5_video_attr *attr, uint64_t format, uint32_t tiling, uint32_t width, uint32_t height, uint64_t a, uint32_t b, uint64_t c) {
	(void)a; (void)b; (void)c;
	CHECK(tiling == 0 && ((width == W && height == H) || (width == display_height * 16 / 9 && height == display_height)));
	memcpy(attr->reserved, &format, sizeof(format));
	memcpy(attr->reserved + 8, &width, sizeof(width));
}
int sceVideoOutRegisterBuffers2(int v, int set, int first, struct ps5_video_buffer *buffers, int n, struct ps5_video_attr *attr, int category, void *option) {
	(void)v; (void)category; (void)option;
	pthread_mutex_lock(&vo.mu);
	CHECK(set >= 0 && set < PS5_VO_SETS && !vo.set[set]);
	/* libSceVideoOut 10.60: fewer than two buffers from a PS5 process, or buffers past slot 15, is INVALID_VALUE. */
	if (first < 0 || n < 2 || first + n > PS5_VO_SLOTS) {
		pthread_mutex_unlock(&vo.mu);
		return (int)0x80290001;
	}
	for (int i = 0; i < n; i++) {
		CHECK(vo.slot[first + i] == NULL);
		CHECK((uintptr_t)buffers[i].data % PS5_VO_ALIGNMENT == 0);
		vo.slot[first + i] = buffers[i].data;
		vo.set_of[first + i] = set;
	}
	vo.set[set] = true;
	memcpy(&vo.attr_format[set], attr->reserved, sizeof(uint64_t));
	memcpy(&vo.width[set], attr->reserved + 8, sizeof(uint32_t));
	pthread_mutex_unlock(&vo.mu);
	return 0;
}
int sceVideoOutUnregisterBuffers(int v, int set) {
	(void)v;
	pthread_mutex_lock(&vo.mu);
	CHECK(vo.set[set]);
	for (int s = 0; s < PS5_VO_SLOTS; s++)
		if (vo.slot[s] && vo.set_of[s] == set) {
			CHECK(s != vo.displayed && s != vo.pending);     /* the display is reading it */
			vo.slot[s] = NULL;
		}
	vo.set[set] = false;
	pthread_mutex_unlock(&vo.mu);
	return 0;
}
int sceVideoOutSubmitFlip(int v, int slot, uint32_t mode, int64_t arg) {
	(void)v; (void)mode; (void)arg;
	pthread_mutex_lock(&vo.mu);
	CHECK(slot >= 0 && slot < PS5_VO_SLOTS && vo.slot[slot] != NULL);
	CHECK(vo.pending < 0);
	if (fail_flips) { fail_flips--; pthread_mutex_unlock(&vo.mu); return -1; }
	vo.pending = slot;
	pthread_mutex_unlock(&vo.mu);
	return 0;
}
static void vblank(void) {
	pthread_mutex_lock(&vo.mu);
	if (vo.pending >= 0) {
		vo.displayed = vo.pending;
		vo.pending = -1;
		vo.events++;
		vo.flips++;
		pthread_cond_signal(&vo.cv);
	}
	pthread_mutex_unlock(&vo.mu);
}
static void *pending_address(void) { pthread_mutex_lock(&vo.mu); void *a = vo.pending < 0 ? NULL : vo.slot[vo.pending]; pthread_mutex_unlock(&vo.mu); return a; }
static void *displayed_address(void) { pthread_mutex_lock(&vo.mu); void *a = vo.displayed < 0 ? NULL : vo.slot[vo.displayed]; pthread_mutex_unlock(&vo.mu); return a; }
static int displayed_slot(void) { pthread_mutex_lock(&vo.mu); const int s = vo.displayed; pthread_mutex_unlock(&vo.mu); return s; }
static unsigned guest_slots(void) {
	pthread_mutex_lock(&vo.mu);
	unsigned n = 0;
	for (int s = PS5_VO_FIRST_SLOT; s < PS5_VO_SLOTS; s++) n += vo.slot[s] != NULL;
	pthread_mutex_unlock(&vo.mu);
	return n;
}
static bool registered(const void *a) {
	pthread_mutex_lock(&vo.mu);
	bool hit = false;
	for (int s = 0; s < PS5_VO_SLOTS; s++) hit |= vo.slot[s] == a;
	pthread_mutex_unlock(&vo.mu);
	return hit;
}
static bool was_unmapped(const void *a) {
	pthread_mutex_lock(&vo.mu);
	bool hit = false;
	for (unsigned i = 0; i < unmapped_n; i++) hit |= unmapped[i] == a;
	pthread_mutex_unlock(&vo.mu);
	return hit;
}

/* ---- the rest of the console ---- */
int sceSystemServiceHideSplashScreen(void) { return 0; }
/* SceShellCore 10.60's side of a suspension (waitReadyForSuspend 0x5d39d0, declareReadyForSuspend 0x5d7bb0): the ready flag is cleared, the event is queued, the flag is
 * looked at every 100 ms, and an app that has not set it within 15 s is crashed. */
#define SHELL_READY_MS 15000
static struct {
	pthread_mutex_t mu;
	bool on, enabled, ready, background;
	int32_t events[8];
	unsigned n;
} shell = { .mu = PTHREAD_MUTEX_INITIALIZER };
int sceSystemServiceGetStatus(void *s) {
	pthread_mutex_lock(&shell.mu);
	const int rc = shell.on ? 0 : -1;
	const int32_t n = (int32_t)shell.n;
	if (!rc) { memcpy(s, &n, sizeof(n)); ((uint8_t *)s)[5] = shell.background; }
	pthread_mutex_unlock(&shell.mu);
	return rc;
}
int sceSystemServiceReceiveEvent(void *e) {
	pthread_mutex_lock(&shell.mu);
	const int rc = shell.n ? 0 : -1;
	if (!rc) { memcpy(e, shell.events, 4); memmove(shell.events, shell.events + 1, sizeof(shell.events) - 4); shell.n--; }
	pthread_mutex_unlock(&shell.mu);
	return rc;
}
int sceSystemServiceEnableSuspendNotification(void) { pthread_mutex_lock(&shell.mu); shell.enabled = true; pthread_mutex_unlock(&shell.mu); return 0; }
int sceSystemServiceDisableSuspendNotification(void) { pthread_mutex_lock(&shell.mu); shell.enabled = false; pthread_mutex_unlock(&shell.mu); return 0; }
int sceSystemServiceDeclareReadyForSuspend(void) {
	pthread_mutex_lock(&shell.mu);
	const bool invalid = shell.ready;
	shell.ready = true;
	pthread_mutex_unlock(&shell.mu);
	return invalid ? (int)0x80940019u : 0;
}
static void shell_event(int32_t type) { pthread_mutex_lock(&shell.mu); CHECK(shell.n < 8); shell.events[shell.n++] = type; pthread_mutex_unlock(&shell.mu); }
static bool shell_enabled(void) { pthread_mutex_lock(&shell.mu); const bool e = shell.enabled; pthread_mutex_unlock(&shell.mu); return e; }
/* ms until the app may be suspended, or -1: crashed */
static int shell_suspend(void) {
	pthread_mutex_lock(&shell.mu); shell.ready = false; pthread_mutex_unlock(&shell.mu);
	shell_event(0x20001000);
	for (int ms = 0; ms <= SHELL_READY_MS; ms += 100) {
		pthread_mutex_lock(&shell.mu);
		const bool ready = shell.ready;
		pthread_mutex_unlock(&shell.mu);
		if (ready) return ms;
		sleep_ms(100);
	}
	return -1;
}
static void *shell_suspend_main(void *ms) { *(int *)ms = shell_suspend(); return NULL; }

/* The guest's disks behind the storage hook: a freeze takes `freeze_ms`, or the caller's whole bound when that is shorter. */
static atomic_uint storage_syncs, storage_freezes, storage_freeze_ms, storage_bound;
static atomic_bool storage_frozen;
static void storage(void *data, bool freeze, unsigned timeout_ms) {
	(void)data;
	if (!freeze) { CHECK(timeout_ms == 0); atomic_store(&storage_frozen, false); atomic_fetch_add(&storage_syncs, 1); return; }
	atomic_store(&storage_bound, timeout_ms);
	if (!atomic_load(&storage_frozen)) {
		const unsigned need = atomic_load(&storage_freeze_ms);
		sleep_ms(need < timeout_ms ? need : timeout_ms);
		atomic_store(&storage_frozen, need <= timeout_ms);
	}
	atomic_fetch_add(&storage_freezes, 1);
}
int sceSystemServiceGetAppIdOfRunningBigApp(void) { return 7; }
int sceKernelGetAppInfo(pid_t pid, struct ps5_app_info *info) { (void)pid; info->app_id = 7; return 0; }
struct ps5_safety_marker ps5_safety_marker_enter(const char *phase) { return (struct ps5_safety_marker){phase, 0}; }
void ps5_safety_marker_leave(struct ps5_safety_marker previous) { (void)previous; }
int ps5_safety_thread_stack(unsigned slot) { (void)slot; return 0; }
void ps5_safety_video(int v) { (void)v; }
int ps5_safety_close(void) { close_handle(); return 0; }
_Noreturn void ps5_process_exit(int code) { fprintf(stderr, "process exit %d\n", code); exit(1); }
void ps5log_emergency_write(const char *s, size_t n) { (void)s; (void)n; }
void ps5log_flush_wait(int ms) { (void)ms; }
struct ps5_input *ps5_input_create(struct wlr_backend *b, struct wl_display *d) { (void)b; (void)d; return (struct ps5_input *)&vo; }
void ps5_input_start(struct ps5_input *i) { (void)i; }
void ps5_input_destroy(struct ps5_input *i) { (void)i; }
void ps5_input_dispatch_pending(struct ps5_input *i) { (void)i; }
bool ps5_input_take_activity(struct ps5_input *i) { (void)i; return false; }
void ps5_input_revalidate(struct ps5_input *i, const char *why, bool hard) { (void)i; (void)why; (void)hard; }
struct ps5_capture *ps5_capture_listen_snapshot(unsigned w, unsigned h, size_t n, void (*s)(void *, void *), uint32_t (*p)(const void *, void *, unsigned, unsigned), void *d) {
	(void)w; (void)h; (void)n; (void)s; (void)p; (void)d;
	return NULL;
}
void ps5_capture_destroy(struct ps5_capture *c) { (void)c; }
int ps5_capture_fd(const struct ps5_capture *c) { (void)c; return -1; }
bool ps5_capture_serve(struct ps5_capture *c) { (void)c; return true; }
int ps5wl_gpud_memory_try_snapshot(struct ps5wl_gpud_memory_usage *usage) { (void)usage; return -1; }
/* No import service: zc_scanout.c runs each import on the loop thread. */
struct ps5_import_svc *ps5_import_svc_create(void (*thread_init)(void)) { (void)thread_init; return NULL; }
bool ps5_import_svc_submit(struct ps5_import_svc *svc, void (*work)(void *), void (*done)(void *), void *job) { (void)svc; (void)work; (void)done; (void)job; return false; }
int ps5_import_svc_event_fd(const struct ps5_import_svc *svc) { (void)svc; return -1; }
unsigned ps5_import_svc_dispatch(struct ps5_import_svc *svc) { (void)svc; return 0; }
void ps5_import_svc_stop(struct ps5_import_svc *svc) { (void)svc; }
void ps5_import_svc_destroy(struct ps5_import_svc *svc) { (void)svc; }

static PFN_vkGetInstanceProcAddr icd_proc;
static VkInstance instance;
void *ps5wl_vulkan_symbol(const char *name) {
	if (strcmp(name, "vkGetInstanceProcAddr") == 0) return (void *)icd_proc;
	return (void *)icd_proc(instance, name);
}

/* gpud's registry. */
#define MAX_HANDLES 32
static struct { uint64_t handle; uint32_t desc[PS5_ZC_DESC_WORDS]; void *memory; } table[MAX_HANDLES];
static unsigned table_n;
struct ps5wl_gpud_scanout_ticket { unsigned slot; };
int ps5wl_gpud_scanout_acquire(uint64_t handle, const uint32_t *desc, size_t words, struct ps5wl_gpud_scanout_ticket **out) {
	CHECK(words == PS5_ZC_DESC_WORDS);
	for (unsigned i = 0; i < table_n; i++) {
		if (table[i].handle != handle || memcmp(table[i].desc, desc, sizeof(table[i].desc))) continue;
		*out = malloc(sizeof(**out));
		(*out)->slot = i;
		return 0;
	}
	return ENOENT;
}
void ps5wl_gpud_scanout_release(struct ps5wl_gpud_scanout_ticket *t) { free(t); }
const void *ps5wl_gpud_scanout_window(const struct ps5wl_gpud_scanout_ticket *t, size_t *bytes) {
	if (bytes) *bytes = EXTENT;
	return table[t->slot].memory;
}

/* ---- compositor side (its own thread) ---- */
static struct wl_display *display;
static struct wlr_backend *backend;
static struct wlr_renderer *renderer;
static struct wlr_output *wlr_out;
static struct wlr_scene *scene;
static struct wlr_scene_output *scene_output;
static struct ps5_zc_scanout *zc;
static struct wl_listener new_output, frame, request_state;

static void render_done(void *data, uint32_t commit_seq) { (void)data; ps5_zc_scanout_render_complete(zc, commit_seq); }
/* ps5wl.c output_frame. */
static void output_frame(struct wl_listener *listener, void *data) {
	(void)listener; (void)data;
	if (!wlr_scene_output_needs_frame(scene_output)) return;
	struct wlr_output_state state;
	wlr_output_state_init(&state);
	/* as ps5wl.c does: the sRGB output must not rule direct scanout out */
	static struct wlr_scene_output_state_options options;
	if (!options.color_transform) options.color_transform = wlr_color_transform_init_linear_to_inverse_eotf(WLR_COLOR_TRANSFER_FUNCTION_SRGB);
	CHECK(options.color_transform && wlr_scene_output_build_state(scene_output, &state, &options));
	CHECK(wlr_output_commit_state(wlr_out, &state));
	wlr_output_state_finish(&state);
}
static void on_request_state(struct wl_listener *listener, void *data) {
	(void)listener;
	const struct wlr_output_event_request_state *event = data;
	CHECK(wlr_output_commit_state(event->output, event->state));
}
static void on_new_output(struct wl_listener *listener, void *data) {
	(void)listener;
	wlr_out = data;
	CHECK(wlr_output_init_render(wlr_out, ps5_allocator_create(backend), renderer));
	struct wlr_output_state state;
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, true);
	wlr_output_state_set_render_format(&state, DRM_FORMAT_XBGR8888);
	CHECK(wlr_output_commit_state(wlr_out, &state));
	wlr_output_state_finish(&state);
	scene_output = wlr_scene_output_create(scene, wlr_out);
	frame.notify = output_frame;
	wl_signal_add(&wlr_out->events.frame, &frame);
	request_state.notify = on_request_state;
	wl_signal_add(&wlr_out->events.request_state, &request_state);
}

static int run_fd[2];
static pthread_mutex_t run_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t run_cond = PTHREAD_COND_INITIALIZER;
static void (*run_fn)(void *);
static void *run_arg;
static bool run_done, server_stop;
static int run_cb(int fd, uint32_t mask, void *data) {
	(void)mask; (void)data;
	char c; CHECK(read(fd, &c, 1) == 1);
	pthread_mutex_lock(&run_lock);
	run_fn(run_arg);
	wl_display_flush_clients(display);
	run_done = true;
	pthread_cond_broadcast(&run_cond);
	pthread_mutex_unlock(&run_lock);
	return 0;
}
static void on_server(void (*fn)(void *), void *arg) {
	pthread_mutex_lock(&run_lock);
	run_fn = fn; run_arg = arg; run_done = false;
	const char c = 1; CHECK(write(run_fd[1], &c, 1) == 1);
	while (!run_done) pthread_cond_wait(&run_cond, &run_lock);
	pthread_mutex_unlock(&run_lock);
}
static void *server_main(void *unused) {
	(void)unused;
	struct wl_event_loop *loop = wl_display_get_event_loop(display);
	while (!server_stop) {
		wl_event_loop_dispatch(loop, 10);
		wl_display_flush_clients(display);
	}
	return NULL;
}
static void stop_cb(void *unused) { (void)unused; server_stop = true; }

/* An overlay (the quit prompt) forces composition; so does a cursor whose pixels wlroots does not hand over (a large one). */
static struct wlr_scene_rect *overlay;
static void overlay_cb(void *show) {
	if (*(bool *)show) {
		const float color[4] = { 0.5f, 0, 0, 0.5f };
		overlay = wlr_scene_rect_create(&scene->tree, 200, 100, color);
		wlr_scene_node_raise_to_top(&overlay->node);
	} else {
		wlr_scene_node_destroy(&overlay->node);
		overlay = NULL;
	}
}
#define LARGE 200
struct pixels { struct wlr_buffer base; uint32_t data[LARGE * LARGE]; };
static void pixels_destroy(struct wlr_buffer *b) { wlr_buffer_finish(b); free(b); }
static bool pixels_begin(struct wlr_buffer *b, uint32_t flags, void **data, uint32_t *format, size_t *stride) {
	(void)flags;
	struct pixels *p = wl_container_of(b, p, base);
	*data = p->data; *format = DRM_FORMAT_ARGB8888; *stride = (size_t)b->width * 4;
	return true;
}
static void pixels_end(struct wlr_buffer *b) { (void)b; }
static const struct wlr_buffer_impl pixels_impl = { .destroy = pixels_destroy, .begin_data_ptr_access = pixels_begin, .end_data_ptr_access = pixels_end };
static struct wlr_output_cursor *cursor;
static void cursor_cb(void *size) {
	if (*(int *)size) {
		struct pixels *p = calloc(1, sizeof(*p));
		memset(p->data, 0xff, sizeof(p->data));
		wlr_buffer_init(&p->base, &pixels_impl, *(int *)size, *(int *)size);
		cursor = wlr_output_cursor_create(wlr_out);
		CHECK(wlr_output_cursor_set_buffer(cursor, &p->base, 0, 0));
		wlr_output_cursor_move(cursor, 100 * (display_height / H), 100 * (display_height / H));      /* (100, 100) of a 1080p guest */
		wlr_buffer_drop(&p->base);
	} else {
		wlr_output_cursor_destroy(cursor);
		cursor = NULL;
	}
	wlr_output_schedule_frame(wlr_out);
}
static void cursor_move_cb(void *at) { wlr_output_cursor_move(cursor, ((int *)at)[0], ((int *)at)[1]); }
static void commits_cb(void *out) { *(uint32_t *)out = wlr_out->commit_seq; }

/* ---- client side ---- */
static struct wl_display *client;
static struct ps5_zc_scanout *global;
struct cimage { struct ps5_zc_image *obj; void *memory; unsigned done; uint32_t last_done; bool failed; };
static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t version) {
	(void)d;
	if (!strcmp(iface, "ps5_zc_scanout")) global = wl_registry_bind(r, name, &ps5_zc_scanout_interface, version);
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener reg_listener = { reg_global, reg_remove };
static void ev_done(void *data, struct ps5_zc_image *o, uint32_t seq) { (void)o; struct cimage *c = data; c->done++; c->last_done = seq; }
static void ev_failed(void *data, struct ps5_zc_image *o, uint32_t reason) { (void)o; struct cimage *c = data; c->failed = true; fprintf(stderr, "image failed %u\n", reason); }
static const struct ps5_zc_image_listener image_listener = { ev_done, ev_failed };
static void sync_client(void) { CHECK(wl_display_roundtrip(client) >= 0); }

/* A guest scanout image: a tiled RADV image in direct memory, or (linear) a dumb one. The guest shows its first W x H pixels. */
static struct cimage *create_image_of(bool linear, unsigned height) {
	const uint64_t handle = 0x10000ull * (table_n + 1);
	CHECK(table_n < MAX_HANDLES);
	void *memory = NULL;
	CHECK(posix_memalign(&memory, PS5_VO_ALIGNMENT, EXTENT) == 0);
	memset(memory, 0x30, EXTENT);
	uint32_t *desc = table[table_n].desc;
	memset(desc, 0, sizeof(table[table_n].desc));
	desc[PS5_ZC_PHYS] = (uint32_t)(uintptr_t)memory;
	desc[PS5_ZC_PHYS + 1] = (uint32_t)((uint64_t)(uintptr_t)memory >> 32);
	desc[PS5_ZC_EXTENT] = (uint32_t)EXTENT;
	desc[PS5_ZC_ALIGNMENT] = linear ? 0x4000 : 0x10000;
	desc[PS5_ZC_WIDTH] = W; desc[PS5_ZC_HEIGHT] = height;
	desc[PS5_ZC_DEPTH] = desc[PS5_ZC_MIPS] = desc[PS5_ZC_LAYERS] = desc[PS5_ZC_SAMPLES] = 1;
	desc[PS5_ZC_FORMAT] = VK_FORMAT_R8G8B8A8_UNORM;
	desc[PS5_ZC_USAGE] = VK_IMAGE_USAGE_SAMPLED_BIT;
	desc[PS5_ZC_FLAGS] = linear ? 0 : VK_IMAGE_CREATE_ALIAS_BIT;
	desc[PS5_ZC_TILING] = linear ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL;
	desc[PS5_ZC_MODIFIER] = 0xffffffffu; desc[PS5_ZC_MODIFIER + 1] = 0x00ffffffu;
	desc[PS5_ZC_PLANES] = 1;
	desc[PS5_ZC_PLANE0_STRIDE] = linear ? W * 4 : 0;
	desc[PS5_ZC_IMAGE_FLAGS] = linear ? PS5_ZC_IMAGE_DUMB_WINDOW : 1;
	table[table_n].handle = handle;
	table[table_n].memory = memory;
	table_n++;
	struct cimage *c = calloc(1, sizeof(*c));
	c->memory = memory;
	struct wl_array array;
	wl_array_init(&array);
	memcpy(wl_array_add(&array, PS5_ZC_DESC_WORDS * 4), desc, PS5_ZC_DESC_WORDS * 4);
	c->obj = ps5_zc_scanout_create_image(global, (uint32_t)handle, (uint32_t)(handle >> 32), W, H, &array);
	wl_array_release(&array);
	ps5_zc_image_add_listener(c->obj, &image_listener, c);
	sync_client();
	CHECK(!c->failed);
	return c;
}
static struct cimage *create_image(bool linear) { return create_image_of(linear, H); }
static void present(struct cimage *c, uint32_t seq) { ps5_zc_image_present(c->obj, seq, 0, 0, W, H); sync_client(); }

/* Wait for a condition, the display untouched. */
#define SETTLE(cond) do { int ms_ = 0; for (; !(cond) && ms_ < 3000; ms_ += 2) { sleep_ms(2); sync_client(); } CHECK(cond); } while (0)
/* Wait for a condition with the display running. */
#define RUN_UNTIL(cond) do { int ms_ = 0; for (; !(cond) && ms_ < 3000; ms_ += 2) { vblank(); sleep_ms(2); sync_client(); } CHECK(cond); } while (0)
/* Let the frame in flight (and any idle re-flip) reach the screen and nothing stay pending. */
static void drain(void) { for (unsigned i = 0; i < 40; i++) { vblank(); sleep_ms(5); sync_client(); } }

/* Present and wait until it is submitted to the display (skipping idle re-flips of what is already there). */
static void present_until_pending(struct cimage *c, uint32_t seq) {
	present(c, seq);
	int ms = 0;
	for (; ms < 3000; ms += 2) {
		void *p = pending_address();
		if (p != NULL && p != displayed_address()) return;
		if (p != NULL) vblank();         /* an idle re-flip in the way */
		sleep_ms(2); sync_client();
	}
	CHECK(!"the frame was never submitted");
}
/* Shows a frame to completion (answered, and no frame waiting for its flip) and returns whether it was scanned out directly. */
static bool show(struct cimage *c, uint32_t seq) {
	const unsigned done = c->done;
	present(c, seq);
	bool direct = false;
	int ms = 0;
	for (; (c->done == done || ms < 40 || (pending_address() && pending_address() != displayed_address())) && ms < 3000; ms += 2) {
		direct |= pending_address() == c->memory;
		vblank(); sleep_ms(2); sync_client();
	}
	CHECK(c->done == done + 1 && c->last_done == seq);
	return direct || displayed_address() == c->memory;
}

/* The render waits of the backend can be held: a composite that is slow, as the compositor sees it. */
static _Atomic bool hold_renders, check_clean;
static atomic_uint cleans_checked;
/* A guest image holds what create_image filled it with. */
static bool guest_clean(const uint8_t *memory) { return memory[0] == 0x30 && !memcmp(memory, memory + 1, EXTENT - 1); }
/* The pixel of a picture in VideoOut's layout that is shown at (x, y) of a 1080p screen. */
static uint32_t shown_at(unsigned x, unsigned y) {
	const uint32_t *p = displayed_address();
	const unsigned scale = displayed_slot() < (int)PS5_VO_FIRST_SLOT ? display_height / H : 1, width = W * scale;
	x *= scale; y *= scale;
	return p[(y / 128) * (128 * width) + (x / 512) * 65536 + tile_offset(x % 512, y % 128)] & 0xffffff;
}
bool __real_wlr_vk_renderer_host_wait(struct wlr_renderer *renderer, uint64_t point, uint64_t timeout_ns);
bool __wrap_wlr_vk_renderer_host_wait(struct wlr_renderer *r, uint64_t point, uint64_t timeout_ns) {
	/* The composite that reads the guest's images has been submitted: none of them may have the pointer in it. */
	if (atomic_load(&check_clean)) { for (unsigned i = 0; i < table_n; i++) CHECK(guest_clean(table[i].memory)); atomic_fetch_add(&cleans_checked, 1); }
	for (unsigned ms = 0; atomic_load(&hold_renders) && ms < 1500; ms += 2) sleep_ms(2);
	return __real_wlr_vk_renderer_host_wait(r, point, timeout_ns);
}
/* The first pixel of the render buffer on screen. */
static uint32_t screen_pixel(void) {
	const uint32_t *p = displayed_address();
	CHECK(p && displayed_slot() < (int)PS5_VO_FIRST_SLOT);
	return p[0] & 0xffffff;
}
static uint32_t screen_colour(unsigned y) { return y & 1 ? 0x404040 : 0x00ff00; }      /* rows in turn, in colours that are the same in RGBA and BGRA */
static void paint(struct cimage *c, uint32_t color) {
	uint32_t *p = c->memory;
	for (size_t i = 0; i < W * H; i++) p[i] = color;
}

static void console_lifecycle(void) {
	pthread_t first;
	int first_ms = 0, ms;

	RUN_UNTIL(shell_enabled());
	shell.on = true;
	sleep_ms(250);
	CHECK(!atomic_load(&storage_syncs) && !atomic_load(&storage_freezes));
	/* the PS button: a sync, no answer owed */
	pthread_mutex_lock(&shell.mu); shell.background = true; pthread_mutex_unlock(&shell.mu);
	RUN_UNTIL(atomic_load(&storage_syncs) == 1);
	CHECK(!atomic_load(&storage_freezes));
	/* rest mode: answered only once the disks are frozen; the resume event thaws them */
	atomic_store(&storage_freeze_ms, 700);
	ms = shell_suspend();
	CHECK(ms >= 700 && ms < 2000 && atomic_load(&storage_frozen));
	shell_event(0x10000000);
	RUN_UNTIL(!atomic_load(&storage_frozen) && atomic_load(&storage_syncs) == 2);
	/* the background flag may follow the warning: the disks stay frozen */
	pthread_mutex_lock(&shell.mu); shell.background = false; pthread_mutex_unlock(&shell.mu);
	sleep_ms(300);
	CHECK(shell_suspend() >= 0 && atomic_load(&storage_frozen));
	pthread_mutex_lock(&shell.mu); shell.background = true; pthread_mutex_unlock(&shell.mu);
	sleep_ms(300);
	CHECK(atomic_load(&storage_frozen) && atomic_load(&storage_syncs) == 2);
	shell_event(0x10000000);
	RUN_UNTIL(atomic_load(&storage_syncs) == 3);
	printf("PASS rest mode: the disks are frozen before the answer and thawed after the resume\n");
	/* close, and a power off during it: both waits get their answer */
	atomic_store(&storage_freeze_ms, 1500);
	CHECK(!pthread_create(&first, NULL, shell_suspend_main, &first_ms));
	sleep_ms(500);
	ms = shell_suspend();
	CHECK(!pthread_join(first, NULL));
	CHECK(first_ms > 0 && first_ms < 3000 && ms >= 0 && ms < 3000 && atomic_load(&storage_frozen));
	RUN_UNTIL(atomic_load(&storage_freezes) == 4);
	shell_event(0x10000000);
	RUN_UNTIL(!atomic_load(&storage_frozen));
	printf("PASS a second warning during the first: both are answered, the disks stay frozen\n");
	/* a freeze that hangs: the answer still comes before the console crashes the app */
	atomic_store(&storage_freeze_ms, 60000);
	ms = shell_suspend();
	CHECK(ms > 0 && ms < SHELL_READY_MS - 1000 && atomic_load(&storage_bound) < SHELL_READY_MS - 1000);
	shell_event(0x10000000);
	RUN_UNTIL(atomic_load(&storage_syncs) == 5);
	printf("PASS a freeze that hangs: answered after %d ms\n", ms);
}

int main(void) {
	setvbuf(stdout, NULL, _IONBF, 0);
	wlr_log_init(WLR_ERROR, NULL);
	if (getenv("PS5WL_TEST_DISPLAY_HEIGHT")) display_height = (unsigned)atoi(getenv("PS5WL_TEST_DISPLAY_HEIGHT"));
	void *library = dlopen(getenv("PS5WL_VULKAN_LIBRARY"), RTLD_NOW | RTLD_LOCAL);
	CHECK(library);
	icd_proc = (PFN_vkGetInstanceProcAddr)dlsym(library, "vk_icdGetInstanceProcAddr");
	VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
	VkInstanceCreateInfo info = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
	CHECK(vkCreateInstance(&info, NULL, &instance) == VK_SUCCESS);
	uint32_t count = 1;
	VkPhysicalDevice physical;
	CHECK(vkEnumeratePhysicalDevices(instance, &count, &physical) == VK_SUCCESS && count == 1);
	renderer = wlr_vk_renderer_create_with_instance(instance, physical);
	CHECK(renderer);

	display = wl_display_create();
	scene = wlr_scene_create();
	CHECK(wlr_renderer_init_wl_shm(renderer, display));
	backend = ps5_backend_create(display);
	CHECK(backend);
	ps5_backend_set_storage_hook(storage, NULL);
	ps5_backend_set_render(backend, renderer, render_done, NULL);
	new_output.notify = on_new_output;
	wl_signal_add(&backend->events.new_output, &new_output);
	zc = ps5_zc_scanout_create(display, backend, renderer, scene);
	CHECK(zc);
	CHECK(!pipe(run_fd));
	wl_event_loop_add_fd(wl_display_get_event_loop(display), run_fd[0], WL_EVENT_READABLE, run_cb, NULL);
	int sv[2];
	CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv));
	CHECK(wl_client_create(display, sv[0]));
	CHECK(wlr_backend_start(backend));
	pthread_t server;
	CHECK(!pthread_create(&server, NULL, server_main, NULL));
	client = wl_display_connect_to_fd(sv[1]);
	CHECK(client);
	struct wl_registry *registry = wl_display_get_registry(client);
	wl_registry_add_listener(registry, &reg_listener, NULL);
	sync_client();
	CHECK(global);
	drain();

	/* 1. A fullscreen guest image is composited while its registration is in progress, then flipped itself; done only after its flip. */
	struct cimage *a = create_image(false), *b = create_image(false), *c = create_image(false);
	CHECK(!show(a, 1) && logged("scanout path=composited reason=registering"));
	RUN_UNTIL(registered(a->memory));
	CHECK(show(a, 2) && displayed_address() == a->memory && logged("scanout path=direct"));
	(void)show(b, 3); (void)show(c, 4);
	RUN_UNTIL(registered(b->memory) && registered(c->memory));
	CHECK(show(a, 5));
	drain();
	present_until_pending(b, 6);
	CHECK(pending_address() == b->memory && displayed_address() == a->memory);
	sleep_ms(30); sync_client();
	CHECK(b->done == 1);                     /* (from seq 3) not yet: a is still on screen */
	vblank();
	SETTLE(b->done == 2 && b->last_done == 6 && displayed_address() == b->memory);
	printf("PASS direct flip of the guest's own memory, done at the flip\n");

	/* 2. A prompt opens: composited; the frame that replaces the guest image on screen is done only when its flip completes, later ones at their render. */
	bool show_it = true, hide_it = false;
	drain();
	log_clear();
	on_server(overlay_cb, &show_it);
	RUN_UNTIL(displayed_slot() < (int)PS5_VO_FIRST_SLOT);
	CHECK(logged("scanout path=composited reason=overlay"));
	on_server(overlay_cb, &hide_it);
	RUN_UNTIL(displayed_address() == b->memory);
	CHECK(logged("scanout path=direct"));
	drain();
	on_server(overlay_cb, &show_it);                 /* composited over our own buffer from here on */
	drain();
	on_server(overlay_cb, &hide_it);
	drain();
	CHECK(show(b, 7));
	drain();
	{
		/* The guest's pointer: drawn into the image on screen.  Showing and moving it takes no commit, and the image never stops being scanned out. */
		int none = 0, small = 16, large = LARGE;
		const unsigned scale = display_height / H;
		uint32_t before = 0, after = 0;
		on_server(cursor_cb, &small);
		drain();
		CHECK(displayed_address() == b->memory && shown_at(104, 104) == 0xffffff && shown_at(140, 140) == 0x303030);
		log_clear();
		on_server(commits_cb, &before);
		for (int i = 1; i <= 50; i++) {
			int to[2] = { (int)scale * (100 + 4 * i), (int)scale * (100 + 2 * i) };
			on_server(cursor_move_cb, to);
			if (i % 5 == 0) vblank();
		}
		SETTLE(shown_at(304, 204) == 0xffffff);
		CHECK(shown_at(104, 104) == 0x303030 && shown_at(290, 190) == 0x303030);
		on_server(commits_cb, &after);
		CHECK(before == after && displayed_address() == b->memory);
		/* The next frame has it from its first vblank; the image that left the screen is the guest's own again when the guest is told. */
		CHECK(show(a, 20) && displayed_address() == a->memory && shown_at(304, 204) == 0xffffff && guest_clean(b->memory));
		CHECK(show(b, 21) && shown_at(304, 204) == 0xffffff && guest_clean(a->memory));
		CHECK(!logged("path=composited"));
		/* A prompt opens: the composite is made of the image on screen, without the pointer in it, and gets it on top. */
		atomic_store(&check_clean, true);
		on_server(overlay_cb, &show_it);
		RUN_UNTIL(displayed_slot() < (int)PS5_VO_FIRST_SLOT);
		CHECK(atomic_load(&cleans_checked) > 0 && shown_at(304, 204) == 0xffffff && guest_clean(b->memory));
		drain();
		on_server(overlay_cb, &hide_it);
		RUN_UNTIL(displayed_address() == b->memory);
		atomic_store(&check_clean, false);
		drain();
		CHECK(shown_at(304, 204) == 0xffffff);
		on_server(cursor_cb, &none);
		SETTLE(guest_clean(b->memory));
		/* A cursor the backend does not get the pixels of. */
		log_clear();
		on_server(cursor_cb, &large);
		RUN_UNTIL(displayed_slot() < (int)PS5_VO_FIRST_SLOT);
		CHECK(logged("scanout path=composited reason=cursor"));
		on_server(cursor_cb, &none);
		RUN_UNTIL(displayed_address() == b->memory);
		drain();
		printf("PASS the pointer is drawn into the shown image, %u moves without a commit\n", 50u);
	}
	/* A frame that has to be composited (a linear image) while b is on screen: its render finishes at once on lavapipe, its flip waits for our vblank. */
	struct cimage *dumb = create_image(true);
	{
		present_until_pending(dumb, 8);
		CHECK(displayed_address() == b->memory && displayed_slot() >= (int)PS5_VO_FIRST_SLOT);
		sleep_ms(200); sync_client();
		CHECK(dumb->done == 0);                  /* rendered, but b is still on screen */
		vblank();
		SETTLE(dumb->done == 1 && dumb->last_done == 8 && displayed_slot() < (int)PS5_VO_FIRST_SLOT);
		drain();
		present_until_pending(dumb, 9);          /* over one of our own buffers: done at the render, before the flip */
		const unsigned flips = vo.flips;
		SETTLE(dumb->last_done == 9);
		CHECK(vo.flips == flips);
		vblank();
	}
	drain();
	CHECK(show(a, 10));
	printf("PASS direct <-> composited transitions keep the image on screen from the guest until it is replaced\n");
	/* Two of a guest's three buffers are scanned out and one is composited, as KWin's are when one did not get one piece of memory: the composite does not read the image on
	 * screen, so every picture has the pointer until the next one replaces it. */
	{
		int none = 0, small = 16;
		struct cimage *const turn[3] = { b, dumb, a };
		on_server(cursor_cb, &small);
		drain();
		for (unsigned i = 0; i < 12; i++) {
			struct cimage *const next = turn[i % 3];
			present_until_pending(next, 400 + i);
			CHECK((pending_address() == next->memory) == (next != dumb));
			CHECK(guest_clean(dumb->memory));
			CHECK(shown_at(104, 104) == 0xffffff);
			vblank();
			SETTLE(next->last_done == 400 + i);
			CHECK(shown_at(104, 104) == 0xffffff);
		}
		on_server(cursor_cb, &none);
		drain();
		printf("PASS the pointer stays on screen while a guest's frames are scanned out and composited in turn\n");
	}

	/* 3. Destroyed while on screen: kept mapped and registered until another frame is on screen, then both let go. */
	drain();
	CHECK(show(c, 11));
	drain();
	void *gone = c->memory;
	ps5_zc_image_destroy(c->obj); sync_client();
	CHECK(!was_unmapped(gone) && registered(gone) && displayed_address() == gone);
	CHECK(show(a, 12));
	(void)show(b, 13);
	RUN_UNTIL(!registered(gone) && was_unmapped(gone));
	printf("PASS an image destroyed on screen stays until it has left the screen\n");

	/* 4. A swapchain of six: they share VideoOut's three free sets and all end up scanned out. */
	struct cimage *more[4];
	for (unsigned i = 0; i < 4; i++) more[i] = create_image(false);
	struct cimage *chain[6] = { a, b, more[0], more[1], more[2], more[3] };
	uint32_t seq = 100;
	for (unsigned round = 0; round < 4; round++)
		for (unsigned i = 0; i < 6; i++) (void)show(chain[i], seq++);
	drain();
	for (unsigned i = 0; i < 6; i++) CHECK(show(chain[i], seq++));
	CHECK(guest_slots() >= 6);
	printf("PASS six images, all scanned out, %u guest slots in use\n", guest_slots());

	/* 5. A linear image cannot be displayed as VideoOut's buffers are: composited, and counted as such. */
	CHECK(!show(dumb, 200) && !show(dumb, 201));
	char line[384];
	CHECK(ps5_zc_scanout_line(line, sizeof(line)) > 0);
	CHECK(strstr(line, " linear=") && strstr(line, " direct=") && !registered(dumb->memory));
	CHECK(show(a, 202));
	printf("PASS a linear image is composited\n%s\n", line);

	/* A fullscreen window that is a line higher than the display, as KWin makes them at some scales: the line over the edge isn't shown, and the rest is neither scaled
	 * nor moved. Scanned out like any other image. */
	{
		struct cimage *tall = create_image_of(false, H + 1), *drawn = create_image_of(true, H + 1);
		(void)show(tall, 210);
		RUN_UNTIL(registered(tall->memory));
		CHECK(show(tall, 211) && displayed_address() == tall->memory);
		uint32_t *rows = drawn->memory;
		for (unsigned y = 0; y <= H; y++)
			for (unsigned x = 0; x < W; x++) rows[y * W + x] = y == H ? 0xffffff : screen_colour(y);
		CHECK(!show(drawn, 212));
		const uint32_t *composite = displayed_address();         /* as lavapipe writes it: row after row */
		if (display_height == H)
			for (unsigned y = 0; y < H; y++)
				for (unsigned x = 0; x < W; x++) CHECK((composite[y * W + x] & 0xffffff) == screen_colour(y));
		CHECK(show(a, 213));
		printf("PASS a picture one line higher than the display loses that line and nothing else\n");
	}

	/* 7. A slow composite: the guest is answered while it runs and draws its next frame into the other buffer (a two-buffer guest: linear images, so composited);
	 * the frame on screen is the one it presented, and it is not answered again before that render has completed. */
	{
		struct cimage *x = create_image(true), *y = create_image(true);
		paint(x, 0x0000ff); paint(y, 0x00ff00);
		(void)show(x, 300); (void)show(y, 301);
		drain();
		atomic_store(&hold_renders, true);
		paint(x, 0x202020);
		present(x, 302);
		for (int ms = 0; ms < 500 && x->last_done != 302; ms += 2) { sleep_ms(2); sync_client(); }
		CHECK(x->last_done == 302);                      /* answered while the composite of 302 is held (up to 1.5 s): fails if done waits for it */
		CHECK(pending_address() == NULL || pending_address() == displayed_address());
		paint(y, 0x404040);                              /* the next frame, drawn into the buffer the guest was given back */
		present(y, 303);
		sleep_ms(100); sync_client();
		CHECK(y->last_done == 301);                      /* one frame ahead at most */
		atomic_store(&hold_renders, false);
		RUN_UNTIL(y->last_done == 303);
		drain();
		CHECK(screen_pixel() == 0x404040);
		printf("PASS the guest draws the next frame while a slow composite runs, one frame ahead at most\n");
	}

	/* 6. A SubmitFlip fails: recovery re-registers the guest sets on the new handle and the image is scanned out again. */
	drain();
	log_clear();
	pthread_mutex_lock(&vo.mu);
	fail_flips = 1;
	pthread_mutex_unlock(&vo.mu);
	present(a, 203);
	RUN_UNTIL(logged("VideoOut recovered"));
	RUN_UNTIL(a->last_done == 203);
	CHECK(registered(a->memory));
	drain();
	CHECK(show(b, 204) && displayed_address() == b->memory);
	printf("PASS direct scanout survives a VideoOut recovery\n");

	/* 8. The new handle's display has 119.88 Hz: the output takes that rate, which tells the guest, and goes on showing its images. */
	CHECK(wlr_out->refresh == 60000);
	atomic_store(&has_120, true);
	drain();
	pthread_mutex_lock(&vo.mu);
	fail_flips = 1;
	pthread_mutex_unlock(&vo.mu);
	present(a, 205);
	RUN_UNTIL(wlr_out->refresh == 119880);
	RUN_UNTIL(a->last_done == 205);
	drain();
	CHECK(show(b, 206) && displayed_address() == b->memory);
	printf("PASS a display that has 119.88 Hz after a recovery\n");

	console_lifecycle();

	on_server(stop_cb, NULL);
	CHECK(!pthread_join(server, NULL));
	printf("direct-scanout-backend: ok\n");
	return 0;
}
