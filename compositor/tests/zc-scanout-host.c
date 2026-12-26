/* The compositor's ps5_zc_scanout Wayland global driven by a real libwayland
 * client over a socketpair, with the real wlroots scene and Vulkan renderer
 * (lavapipe is only the host driver) and gpud's ticket API replaced by a table.
 * The core's export cache needs:
 *   - up to PS5_ZC_MAX_IMAGES images live at once, present on any of them;
 *   - switching images never fails the previous one (it stays presentable);
 *   - one frame in flight PER IMAGE (second present before done: failed EBUSY);
 *   - a superseded pending frame is completed by the commit showing the next;
 *   - failed(35 = EAGAIN) happens only when MAX images are imported, before any
 *     acquire, and a retry with the SAME handle works after a destroy;
 *   - every other refusal keeps its real errno and is terminal;
 *   - destroying an image with a pending present sends nothing;
 *   - tickets balance: every acquire is released;
 *   - the driver lets go of an image's pages with the image: a guest that is powered off destroys its last one, and no frame has to follow.
 * Images include a blob backed by a mapped host window and 2D dumb windows:
 * both are sampled by Vulkan without staging or uploading the pixels. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
#include <drm_fourcc.h>
#include <vulkan/vulkan.h>
#include <wayland-client.h>
#include <wayland-server-core.h>
#include <wlr/backend/interface.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/vulkan.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>
#include <ps5wl_vulkan.h>
#include "ps5-zc-scanout-client-protocol.h"
#include "ps5wl_gpud.h"
#include "zc_scanout.h"
#include "guest_clock.h"
#include "import_service.h"
#include "display_pipe.h"
#include "zc_desc.h"
#include "ps5_dumb_scanout_wire.h"

#define W 1920u
#define H 1080u
#define STRIDE (W * 4u)
#define WINDOW (((size_t)STRIDE * H + 0x3fff) & ~(size_t)0x3fff)
#define MAX_IMAGES 34u

/* ---- host stand-ins for the PS5 pieces zc_scanout.c links against ---- */
static PFN_vkGetInstanceProcAddr icd_proc;
static VkInstance instance;
void *ps5wl_vulkan_symbol(const char *name) {
	if (strcmp(name, "vkGetInstanceProcAddr") == 0) return (void *)icd_proc;
	return (void *)icd_proc(instance, name);
}
static char last_trace[1024];
#if PS5WL_DISPLAY_PIPE
static char pd_lines[128][512];
static unsigned pd_n;
#endif
void ps5log(const char *fmt, ...) {
	va_list ap; va_start(ap, fmt); fputs("ps5log: ", stderr); vfprintf(stderr, fmt, ap); fputc('\n', stderr); va_end(ap);
	if (!strncmp(fmt, "%s", 2)) {
		va_start(ap, fmt); const char *a = va_arg(ap, const char *);
		if (a && !strncmp(a, "zc-trace", 8)) snprintf(last_trace, sizeof(last_trace), "%s", a);
#if PS5WL_DISPLAY_PIPE
		if (a && !strncmp(a, "display-pipe", 12) && pd_n < 128) snprintf(pd_lines[pd_n++], sizeof(pd_lines[0]), "%s", a);
#endif
		va_end(ap);
	}
}
struct ps5_safety_marker { const char *phase; long entered_ms; };
struct ps5_safety_marker ps5_safety_marker_enter(const char *phase) { return (struct ps5_safety_marker){phase, 0}; }
void ps5_safety_marker_leave(struct ps5_safety_marker previous) { (void)previous; }
int sceKernelMunmap(void *a, size_t n) { (void)a; (void)n; return 0; }
int sceKernelMapDirectMemory(void **a, size_t n, int p, int f, intptr_t o, size_t al) { (void)a; (void)n; (void)p; (void)f; (void)o; (void)al; return -1; }  /* 3D images are not used here */
static void (*vblank_notify)(void *, uint64_t);
static void *vblank_data;
static unsigned guest_present_calls;
/* No import service: zc_scanout.c then runs each import on the loop thread, the same work and done calls. The service's own thread is
 * import-service-host.c's subject. */
struct ps5_import_svc *ps5_import_svc_create(void (*thread_init)(void)) { (void)thread_init; return NULL; }
bool ps5_import_svc_submit(struct ps5_import_svc *svc, void (*work)(void *), void (*done)(void *), void *job) {
	(void)svc; (void)work; (void)done; (void)job; return false;
}
int ps5_import_svc_event_fd(const struct ps5_import_svc *svc) { (void)svc; return -1; }
unsigned ps5_import_svc_dispatch(struct ps5_import_svc *svc) { (void)svc; return 0; }
void ps5_import_svc_stop(struct ps5_import_svc *svc) { (void)svc; }
void ps5_import_svc_destroy(struct ps5_import_svc *svc) { (void)svc; }
int ps5_safety_thread_stack(unsigned slot) { (void)slot; return 0; }
void ps5_backend_guest_present(struct wlr_backend *backend) {
	(void)backend;
	guest_present_calls++;
}
bool ps5_backend_stall_report(struct wlr_backend *backend, uint64_t now_ns) { (void)backend; (void)now_ns; return false; }
void ps5_backend_set_vblank(struct wlr_backend *backend, void (*notify)(void *, uint64_t), void *data) {
	(void)backend;
	vblank_notify = notify;
	vblank_data = data;
}
static unsigned schedule_frames;
void __wrap_wlr_output_schedule_frame(struct wlr_output *output) { (void)output; schedule_frames++; }

/* gpud's registry: handle -> descriptor + window. acquire/release counted. */
#define MAX_HANDLES 64
static struct { uint64_t handle; uint32_t desc[PS5_ZC_DESC_WORDS]; void *window; size_t bytes; } table[MAX_HANDLES];
static unsigned table_n, acquires, releases;
struct ps5wl_gpud_scanout_ticket { unsigned slot; };
int ps5wl_gpud_scanout_acquire(uint64_t handle, const uint32_t *desc, size_t words,
		struct ps5wl_gpud_scanout_ticket **out) {
	if (words != PS5_ZC_DESC_WORDS) return EINVAL;
	for (unsigned i = 0; i < table_n; i++) {
		if (table[i].handle != handle) continue;
		if (memcmp(table[i].desc, desc, sizeof(table[i].desc))) return EACCES;
		struct ps5wl_gpud_scanout_ticket *t = malloc(sizeof(*t));
		t->slot = i;
		*out = t;
		acquires++;
		return 0;
	}
	return ENOENT;
}
void ps5wl_gpud_scanout_release(struct ps5wl_gpud_scanout_ticket *t) { if (t) { releases++; free(t); } }
const void *ps5wl_gpud_scanout_window(const struct ps5wl_gpud_scanout_ticket *t, size_t *bytes) {
	if (bytes) *bytes = table[t->slot].bytes;
	return table[t->slot].window;
}

struct stall_arg { uint64_t now, limit; unsigned n; };
static uint64_t stall_now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static struct ps5_zc_scanout *zc;
static void stall_cb(void *p) { struct stall_arg *a = p; a->n = ps5_zc_scanout_stall_report(zc, a->now, a->limit); }
/* ---- server side ---- */
static struct wl_display *display;
static struct wlr_scene *scene;
static struct wlr_renderer *renderer;
static struct wlr_backend backend;
static struct wlr_output output;
static struct ps5_zc_scanout *zc;
static pthread_t server_thread;
static pthread_mutex_t server_lock = PTHREAD_MUTEX_INITIALIZER;
static int wake_fd[2];
static volatile bool server_stop;

static void *server_main(void *unused) {
	(void)unused;
	struct wl_event_loop *loop = wl_display_get_event_loop(display);
	while (!server_stop) {
		wl_event_loop_dispatch(loop, -1);
		wl_display_flush_clients(display);
	}
	return NULL;
}
static int wake_cb(int fd, uint32_t mask, void *data) {
	(void)mask; (void)data;
	char b; (void)!read(fd, &b, 1);
	return 0;
}
/* Run fn on the server thread (serialized with request dispatch) and wait. */
static void (*pending_fn)(void *); static void *pending_arg; static pthread_cond_t done_cond = PTHREAD_COND_INITIALIZER; static bool fn_done;
static int run_cb(int fd, uint32_t mask, void *data) {
	(void)mask; (void)data;
	char b; (void)!read(fd, &b, 1);
	pthread_mutex_lock(&server_lock);
	if (pending_fn) {                                     /* the shutdown wake carries no work */
		pending_fn(pending_arg);
		pending_fn = NULL;
		wl_display_flush_clients(display);
	}
	fn_done = true;
	pthread_cond_broadcast(&done_cond);
	pthread_mutex_unlock(&server_lock);
	return 0;
}
static int run_fd[2];
static void on_server(void (*fn)(void *), void *arg) {
	pthread_mutex_lock(&server_lock);
	pending_fn = fn; pending_arg = arg; fn_done = false;
	char b = 1; (void)!write(run_fd[1], &b, 1);
	while (!fn_done) pthread_cond_wait(&done_cond, &server_lock);
	pthread_mutex_unlock(&server_lock);
}

/* ---- client side ---- */
static struct wl_display *client;
static struct ps5_zc_scanout *zc_global;
struct cimage {
	struct ps5_zc_image *obj;
	uint64_t handle;
	unsigned done_count; uint32_t last_done;
	bool failed; uint32_t reason;
};
static struct ps5_zc_scanout *bound;
static uint64_t last_vblank;
static void ev_vblank(void *data, struct ps5_zc_scanout *global, uint32_t lo, uint32_t hi) {
	(void)data; (void)global;
	last_vblank = (uint64_t)lo | ((uint64_t)hi << 32);
}
static const struct ps5_zc_scanout_listener clock_listener = { ev_vblank };
static void emit_vblank(void *data) {
	assert(vblank_notify);
	vblank_notify(vblank_data, *(uint64_t *)data);
}
static struct wl_compositor *wl_compositor;
static struct wl_shm *shm;
static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
	(void)d;
	if (!strcmp(iface, "ps5_zc_scanout")) bound = wl_registry_bind(r, name, &ps5_zc_scanout_interface, ver);
	if (!strcmp(iface, "wl_compositor")) wl_compositor = wl_registry_bind(r, name, &wl_compositor_interface, 4);
	if (!strcmp(iface, "wl_shm")) shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener reg_listener = {reg_global, reg_remove};
static void ev_done(void *data, struct ps5_zc_image *o, uint32_t seq) { struct cimage *c = data; (void)o; c->done_count++; c->last_done = seq; }
static void ev_failed(void *data, struct ps5_zc_image *o, uint32_t reason) { struct cimage *c = data; (void)o; c->failed = true; c->reason = reason; }
static const struct ps5_zc_image_listener img_listener = {ev_done, ev_failed};

static void sync_client(void) { assert(wl_display_roundtrip(client) >= 0); }

static uint64_t next_handle = 0x10002;
static void make_export(uint64_t *handle, uint32_t desc[PS5_ZC_DESC_WORDS]) {
	assert(table_n < MAX_HANDLES);
	void *win = NULL;
	assert(posix_memalign(&win, 16384, WINDOW) == 0);
	memset(win, 0x40, WINDOW);
	*handle = next_handle; next_handle += 0x10000;
	ps5wl_dumb_desc_fill(desc, (uint64_t)(uintptr_t)win, WINDOW, W, H, STRIDE, 1);
	table[table_n].handle = *handle;
	memcpy(table[table_n].desc, desc, sizeof(table[table_n].desc));
	table[table_n].window = win; table[table_n].bytes = WINDOW;
	table_n++;
}
static struct cimage *create_image(uint64_t handle, const uint32_t *desc) {
	struct cimage *c = calloc(1, sizeof(*c));
	c->handle = handle;
	struct wl_array arr;
	wl_array_init(&arr);
	memcpy(wl_array_add(&arr, PS5_ZC_DESC_WORDS * 4), desc, PS5_ZC_DESC_WORDS * 4);
	c->obj = ps5_zc_scanout_create_image(bound, (uint32_t)handle, (uint32_t)(handle >> 32), W, H, &arr);
	wl_array_release(&arr);
	ps5_zc_image_add_listener(c->obj, &img_listener, c);
	sync_client();
	return c;
}
static void destroy_image(struct cimage *c) { ps5_zc_image_destroy(c->obj); sync_client(); free(c); }

static unsigned scene_enabled(void) {
	unsigned n = 0;
	struct wlr_scene_node *node;
	wl_list_for_each(node, &scene->tree.children, link) if (node->enabled) n++;
	return n;
}
static unsigned scene_nodes(void) {
	unsigned n = 0;
	struct wlr_scene_node *node;
	wl_list_for_each(node, &scene->tree.children, link) n++;
	return n;
}
struct commit_arg { uint32_t seq; bool direct; };
static void emit_present(void *a) {
	struct commit_arg *c = a;
	/* the backend's commit event: the render pass is SUBMITTED, not complete. The committed buffer is a render target, or (direct) the shown guest image itself. */
	static struct wlr_buffer render_target;
	struct wlr_output_state state = {.committed = WLR_OUTPUT_STATE_BUFFER, .buffer = &render_target};
	struct wlr_scene_node *node;
	wl_list_for_each(node, &scene->tree.children, link)
		if (c->direct && node->enabled && node->type == WLR_SCENE_NODE_BUFFER) state.buffer = wlr_scene_buffer_from_node(node)->buffer;
	assert(state.buffer && (state.buffer != &render_target) == c->direct);
	struct wlr_output_event_commit ev = {.output = &output, .state = &state};
	wl_signal_emit_mutable(&output.events.commit, &ev);
}
static void commit_seq(uint32_t seq, bool direct) { struct commit_arg a = {seq, direct}; on_server(emit_present, &a); sync_client(); }
static uint32_t hw_seq;
/* backend.c render_ready(): the render worker saw the commit's timeline complete.
 * Failing mutants (this test only; each must abort it):  -DZCRW_MUTANT_NO_COMPLETE  the completion is never reported;
 *                                                         -DZCRW_MUTANT_STALE_SEQ    it is reported for the previous commit. */
static void render_complete_cb(void *a) { ps5_zc_scanout_render_complete(zc, *(uint32_t *)a); }
static void complete_render(uint32_t seq) {
#if defined(ZCRW_MUTANT_NO_COMPLETE)
	(void)seq;
#else
#if defined(ZCRW_MUTANT_STALE_SEQ)
	seq -= 1;
#endif
	on_server(render_complete_cb, &seq); sync_client();
#endif
}
static void commit_only(void) { hw_seq = output.commit_seq + 1; output.commit_seq = hw_seq; commit_seq(hw_seq, false); }
static void commit_direct(void) { hw_seq = output.commit_seq + 1; output.commit_seq = hw_seq; commit_seq(hw_seq, true); }
static void flip(void) { commit_only(); complete_render(hw_seq); }
static void present(struct cimage *c, uint32_t seq) { ps5_zc_image_present(c->obj, seq, 0, 0, W, H); sync_client(); }
static unsigned queued_scene_calls(void) { unsigned n = 0; (void)n; return scene_enabled(); }

static struct wlr_scene_tree *guest_scene;
static struct wlr_scene_surface *guest_shm;
static struct wl_listener guest_surface_new, guest_surface_commit, guest_surface_destroy;
static bool uploaded_in_place;

static void guest_commit(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_surface *surface = data;
	const struct wlr_surface_state *state = &surface->current;
	if ((state->committed & WLR_SURFACE_STATE_BUFFER) &&
			state->buffer_width > 0 && state->buffer_height > 0 && !state->buffer)
		uploaded_in_place = true;
	ps5_zc_scanout_guest_commit(zc, guest_scene, state);
}

static void guest_gone(struct wl_listener *listener, void *data) {
	(void)data;
	wl_list_remove(&listener->link);
	wl_list_remove(&guest_surface_commit.link);
	wlr_scene_node_destroy(&guest_scene->node);
}

static void guest_create(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_surface *surface = data;
	guest_scene = wlr_scene_tree_create(&scene->tree);
	assert(guest_scene);
	guest_shm = wlr_scene_surface_create(guest_scene, surface);
	assert(guest_shm);
	wl_signal_add(&surface->events.commit, &guest_surface_commit);
	wl_signal_add(&surface->events.destroy, &guest_surface_destroy);
}

static void guest_attach(struct wl_surface *surface, struct wl_buffer *buffer) {
	wl_surface_attach(surface, buffer, 0, 0);
	wl_surface_damage_buffer(surface, 0, 0, 64, 64);
	wl_surface_commit(surface);
	sync_client();
}

static void assert_guest_shm_shown(void *expected) {
	double x, y;
	struct wlr_scene_node *shown = wlr_scene_node_at(&scene->tree.node, 0.5, 0.5, &x, &y);
	assert(shown);
	if (*(bool *)expected) {
		assert(shown == &guest_shm->buffer->node);
	} else {
		assert(shown->type == WLR_SCENE_NODE_BUFFER && !guest_scene->node.enabled);
	}
}

static void assert_shm_uploaded_in_place(void *unused) {
	(void)unused;
	assert(uploaded_in_place);
}

#if PS5WL_DISPLAY_PIPE
/* The hooks that backend.c / ps5wl.c fire around a frame, called on the server thread like the real ones. Failing mutants (this
 * test only; each must abort it):  -DPDISP_MUTANT_NO_RENDER_END  the render_end hook is removed;
 *                                  -DPDISP_MUTANT_SWAP_STAMPS    the flip stamp is taken before the present instead of after done. */
enum { PD_EVENT, PD_BEGIN, PD_RS, PD_RE, PD_BACKEND_COMMIT, PD_END, PD_FLIP };
struct pd_step_arg { int step; uint32_t cs; struct timespec stamp; };
static void pd_run(void *a) {
	struct pd_step_arg *p = a;
	switch (p->step) {
	case PD_EVENT: PDISP_FRAME_EVENT(PDISP_EV_FLIP_READY); break;
	case PD_BEGIN: PDISP_OUTPUT_FRAME_BEGIN(); break;
	case PD_RS: PDISP_RENDER_START(); break;
	case PD_RE:
#ifndef PDISP_MUTANT_NO_RENDER_END
		PDISP_RENDER_END();
#endif
		break;
	case PD_BACKEND_COMMIT: PDISP_BACKEND_COMMIT(output.commit_seq + 1); break;
	case PD_END: PDISP_OUTPUT_FRAME_END(); break;
	case PD_FLIP: PDISP_FLIP_COMPLETE(&p->stamp, p->cs); break;
	}
}
static void pd_step(int step, uint32_t cs, const struct timespec *stamp) {
	struct pd_step_arg a = {.step = step, .cs = cs};
	if (stamp) a.stamp = *stamp;
	on_server(pd_run, &a);
}
/* One composed frame after a present: [event], output_frame, render 4 ms, commit (the zc listener sends done), frame callbacks,
 * the flip completes 6 ms later and is handled 2 ms after its stamp. */
static void pd_frame(bool idle) {
	struct timespec stamp;
#ifdef PDISP_MUTANT_SWAP_STAMPS
	clock_gettime(CLOCK_MONOTONIC, &stamp);
#endif
	if (!idle) pd_step(PD_EVENT, 0, NULL);
	pd_step(PD_BEGIN, 0, NULL); usleep(500);
	pd_step(PD_RS, 0, NULL); usleep(4000);
	pd_step(PD_RE, 0, NULL);
	const uint32_t cs = output.commit_seq + 1;
	pd_step(PD_BACKEND_COMMIT, 0, NULL);
	commit_only();                                            /* the commit listener in zc_scanout.c: composed, no done yet */
	usleep(500); pd_step(PD_END, 0, NULL);                    /* output_frame returns: the render is still on the GPU */
	usleep(1500); complete_render(hw_seq);                    /* the render worker's report: done */
	usleep(6000);
#ifndef PDISP_MUTANT_SWAP_STAMPS
	clock_gettime(CLOCK_MONOTONIC, &stamp);
#endif
	usleep(2000);
	pd_step(PD_FLIP, cs, &stamp);
}
static unsigned bkt_of(uint64_t us) { return us ? 64u - (unsigned)__builtin_clzll(us) : 0; }
static unsigned pd_below(const struct pdisp_hist *h, uint64_t us) { unsigned n = 0; for (unsigned i = 0; i < bkt_of(us); i++) n += h->b[i]; return n; }
static const char *pd_line(const char *needle) { for (unsigned i = 0; i < pd_n; i++) if (strstr(pd_lines[i], needle)) return pd_lines[i]; return NULL; }
#endif

struct replace_arg { struct wlr_renderer *replacement; struct wlr_compositor *compositor; };
static void replace_renderer_cb(void *p) {
	struct replace_arg *a = p;
	struct wlr_renderer *old = renderer;
	wlr_compositor_set_renderer(a->compositor, a->replacement);
	renderer = a->replacement;
#ifndef ZCR_MUTANT_NO_REBIND
	ps5_zc_scanout_set_renderer(zc, a->replacement, false);
#endif
	wlr_renderer_destroy(old);
}

/* The driver's import of one guest window: gpud can give the pages back only once it is freed. */
static const void *watched_window;
static VkDeviceMemory watched_memory;
VKAPI_ATTR VkResult VKAPI_CALL vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *alloc,
		VkDeviceMemory *memory) {
	static PFN_vkAllocateMemory next;
	if (!next) next = (PFN_vkAllocateMemory)dlsym(RTLD_NEXT, "vkAllocateMemory");
	VkResult rc = next(device, info, alloc, memory);
	for (const VkBaseInStructure *in = info->pNext; in && rc == VK_SUCCESS; in = in->pNext)
		if (in->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT && watched_window &&
				((const VkImportMemoryHostPointerInfoEXT *)in)->pHostPointer == watched_window) {
			assert(!watched_memory);
			watched_memory = *memory;
		}
	return rc;
}
VKAPI_ATTR void VKAPI_CALL vkFreeMemory(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks *alloc) {
	static PFN_vkFreeMemory next;
	if (!next) next = (PFN_vkFreeMemory)dlsym(RTLD_NEXT, "vkFreeMemory");
	if (memory && memory == watched_memory) watched_memory = VK_NULL_HANDLE;
	next(device, memory, alloc);
}

/* What the compositor draws into. */
struct target { struct wlr_buffer base; struct wlr_host_memory_attributes host; };
static void target_destroy(struct wlr_buffer *base) {
	struct target *t = wl_container_of(base, t, base);
	wlr_buffer_finish(base);
	free(t->host.data);
	free(t);
}
static bool target_host_memory(struct wlr_buffer *base, struct wlr_host_memory_attributes *attrs) {
	struct target *t = wl_container_of(base, t, base);
	*attrs = t->host;
	return true;
}
static const struct wlr_buffer_impl target_impl = {.destroy = target_destroy, .get_host_memory = target_host_memory};
static struct wlr_buffer *target;
/* A frame of the shown image, drawn by the real renderer and completed. */
static void draw_shown(void *unused) {
	(void)unused;
	if (!target) {
		struct target *t = calloc(1, sizeof(*t));
		assert(t);
		t->host.size = 1u << 20;
		t->host.format = DRM_FORMAT_XRGB8888;
		assert(posix_memalign(&t->host.data, 16384, t->host.size) == 0);
		wlr_buffer_init(&t->base, &target_impl, 256, 256);
		target = &t->base;
	}
	struct wlr_buffer *shown = NULL;
	struct wlr_scene_node *node;
	wl_list_for_each(node, &scene->tree.children, link)
		if (node->enabled && node->type == WLR_SCENE_NODE_BUFFER) shown = wlr_scene_buffer_from_node(node)->buffer;
	assert(shown);
	struct wlr_texture *texture = wlr_texture_from_buffer(renderer, shown);
	struct wlr_render_pass *pass = wlr_renderer_begin_buffer_pass(renderer, target, NULL);
	assert(texture && pass);
	wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){.texture = texture, .dst_box = {0, 0, 256, 256}});
	assert(wlr_render_pass_submit(pass));
	assert(wlr_vk_renderer_host_wait(renderer, wlr_vk_renderer_host_submit_point(renderer), 2000000000ull));
	wlr_texture_destroy(texture);
}
/* A surface's new pixels: their upload is recorded now and submitted with the next frame. It takes the command buffer the last frame was drawn with. */
static struct wlr_texture *uploaded;
static void upload_pixels(void *unused) {
	(void)unused;
	static const uint32_t pixels[16 * 16];
	uploaded = wlr_texture_from_pixels(renderer, DRM_FORMAT_XRGB8888, 16 * 4, 16, 16, pixels);
	assert(uploaded);
}
static void drop_drawing(void *unused) { (void)unused; wlr_texture_destroy(uploaded); wlr_buffer_drop(target); target = NULL; }

static void off_cb(void *arg) { (void)arg; ps5_zc_scanout_off(zc); }

int main(void) {
	{
		int x, y, w, h;
		ps5_zc_fit(1920, 1080, 3840, 2160, &x, &y, &w, &h);
		assert(x == 0 && y == 0 && w == 3840 && h == 2160);
		ps5_zc_fit(1920, 1080, 1920, 1080, &x, &y, &w, &h);
		assert(x == 0 && y == 0 && w == 1920 && h == 1080);
		ps5_zc_fit(1440, 1080, 3840, 2160, &x, &y, &w, &h);
		assert(w == 2880 && h == 2160 && x == 480 && y == 0);
		printf("fit: 1080p guest image fills a 4K output, aspect kept\n");
	}
	setvbuf(stdout, NULL, _IONBF, 0);
	wlr_log_init(WLR_ERROR, NULL);
	void *library = dlopen(getenv("PS5WL_VULKAN_LIBRARY"), RTLD_NOW | RTLD_LOCAL);
	assert(library);
	icd_proc = (PFN_vkGetInstanceProcAddr)dlsym(library, "vk_icdGetInstanceProcAddr");
	VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
	VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
	assert(vkCreateInstance(&info, NULL, &instance) == VK_SUCCESS);
	uint32_t count = 1;
	VkPhysicalDevice physical;
	assert(vkEnumeratePhysicalDevices(instance, &count, &physical) == VK_SUCCESS && count == 1);
	renderer = wlr_vk_renderer_create_with_instance(instance, physical);
	assert(renderer);

	display = wl_display_create();
	scene = wlr_scene_create();
	assert(wlr_renderer_init_wl_shm(renderer, display));
	struct wlr_compositor *compositor = wlr_compositor_create(display, 5, renderer);
	assert(compositor);
	guest_surface_new.notify = guest_create;
	guest_surface_commit.notify = guest_commit;
	guest_surface_destroy.notify = guest_gone;
	wl_signal_add(&compositor->events.new_surface, &guest_surface_new);
	wl_signal_init(&backend.events.new_output);
	wl_signal_init(&backend.events.destroy);
	wl_signal_init(&output.events.commit);
	wl_signal_init(&output.events.destroy);
	wl_list_init(&output.cursors);
	zc = ps5_zc_scanout_create(display, &backend, renderer, scene);
	assert(zc);
	wl_signal_emit_mutable(&backend.events.new_output, &output);   /* the single VideoOut output */
	assert(!pipe(run_fd));
	wl_event_loop_add_fd(wl_display_get_event_loop(display), run_fd[0], WL_EVENT_READABLE, run_cb, NULL);
	(void)wake_cb; (void)wake_fd;
	int sv[2];
	assert(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv));
	assert(wl_client_create(display, sv[0]));
	assert(!pthread_create(&server_thread, NULL, server_main, NULL));
	client = wl_display_connect_to_fd(sv[1]);
	assert(client);
	struct wl_registry *registry = wl_display_get_registry(client);
	wl_registry_add_listener(registry, &reg_listener, NULL);
	sync_client();
	assert(bound && wl_compositor && shm);
	assert(ps5_zc_scanout_get_version(bound) == 2);
	ps5_zc_scanout_add_listener(bound, &clock_listener, NULL);
	sync_client(); /* Process the registry bind before delivering a server-initiated event. */
	/* Before the guest clock is measured a flip time must not reach the guest; after, it arrives on the guest's clock, the lead early. */
	uint64_t sample_vblank = 0x1000000123456789ull;
	on_server(emit_vblank, &sample_vblank);
	sync_client();
	assert(last_vblank == 0);
	ps5_guest_clock_set_origin(0x1000000000000000ull);
	on_server(emit_vblank, &sample_vblank);
	sync_client();
	assert(last_vblank == 0x123456789ull - PS5_GUEST_VBLANK_LEAD_NS);
	ps5_guest_clock_set_origin(0);

	struct cimage *img[MAX_IMAGES + 2] = {0};
	uint64_t h[MAX_IMAGES + 2];
	uint32_t d[MAX_IMAGES + 2][PS5_ZC_DESC_WORDS];
	for (unsigned i = 0; i < MAX_IMAGES + 2; i++) make_export(&h[i], d[i]);
	/* The first image exercises the Venus blob window using the same ticket,
	 * image_ready/present/done and GPU sampling path as the other images. */
	d[0][PS5_ZC_IMAGE_FLAGS] = PS5_ZC_IMAGE_BLOB_WINDOW;
	memcpy(table[0].desc, d[0], sizeof(d[0]));
	assert(ps5_zc_desc_check_blob(d[0], W, H) == 0);
	uint32_t bad_blob[PS5_ZC_DESC_WORDS];
	memcpy(bad_blob, d[0], sizeof(bad_blob));
	bad_blob[PS5_ZC_PLANE0_OFFSET] = 4;
	assert(ps5_zc_desc_check_blob(bad_blob, W, H) == 0);
	bad_blob[PS5_ZC_PLANE0_OFFSET] = WINDOW;
	assert(ps5_zc_desc_check_blob(bad_blob, W, H) != 0);
	/* The second is a tiled image on scattered guest pages, sampled where gpud mapped them (sceKernelMapDirectMemory fails here: it must
	 * not be mapped by a physical address). */
	const size_t storage_bytes = (WINDOW + 0x1fffff) & ~(size_t)0x1fffff;
	assert(posix_memalign(&table[1].window, 0x10000, storage_bytes) == 0);
	memset(table[1].window, 0x40, storage_bytes);
	table[1].bytes = storage_bytes;
	d[1][PS5_ZC_PHYS] = (uint32_t)(uintptr_t)table[1].window;
	d[1][PS5_ZC_PHYS + 1] = (uint32_t)((uint64_t)(uintptr_t)table[1].window >> 32);
	d[1][PS5_ZC_EXTENT] = (uint32_t)storage_bytes;
	d[1][PS5_ZC_ALIGNMENT] = 0x10000;
	d[1][PS5_ZC_TILING] = VK_IMAGE_TILING_OPTIMAL;
	d[1][PS5_ZC_FLAGS] = VK_IMAGE_CREATE_ALIAS_BIT;
	d[1][PS5_ZC_PLANE0_STRIDE] = 0;
	d[1][PS5_ZC_IMAGE_FLAGS] = PS5_ZC_IMAGE_STORAGE_WINDOW;
	memcpy(table[1].desc, d[1], sizeof(d[1]));
	assert(ps5_zc_desc_check_storage(d[1], W, H) == 0);
	assert(ps5_zc_desc_check(d[1], W, H) != 0);                              /* never taken for a physical extent */
	uint32_t bad_storage[PS5_ZC_DESC_WORDS];
	memcpy(bad_storage, d[1], sizeof(bad_storage));
	bad_storage[PS5_ZC_PHYS] += 0x4000;                                     /* not aligned for the tiling */
	assert(ps5_zc_desc_check_storage(bad_storage, W, H) != 0);

	/* 1. three live images, no failure, every one imported once. */
	for (unsigned i = 0; i < 3; i++) img[i] = create_image(h[i], d[i]);
	assert(acquires == 3 && !img[0]->failed && !img[1]->failed && !img[2]->failed);
	assert(scene_nodes() == 3 && scene_enabled() == 0);
	puts("three live images imported, none shown yet");

	/* 2. present A, the flip completes it. */
	present(img[0], 1);
	assert(scene_enabled() == 1 && img[0]->done_count == 0 && schedule_frames >= 1);
	flip();
	assert(img[0]->done_count == 1 && img[0]->last_done == 1 && !img[0]->failed);
	puts("present A -> done after the flip");

	/* 3. switch to B and back to A: nothing fails, nothing is re-imported. */
	present(img[1], 2); flip();
	assert(img[1]->done_count == 1 && !img[0]->failed && scene_enabled() == 1);
	present(img[0], 3); flip();
	assert(img[0]->done_count == 2 && img[0]->last_done == 3 && !img[0]->failed && !img[1]->failed);
	present(img[2], 4); flip();
	present(img[1], 5); flip();
	assert(acquires == 3 && releases == 0 && scene_enabled() == 1);
	for (unsigned i = 0; i < 3; i++) assert(!img[i]->failed);
	puts("flips between three cached images: all stay valid, no re-import, one node shown");

	/* 4. B presented while A's frame is still pending: both complete on the next commit. */
	present(img[0], 6);
	present(img[1], 7);
	assert(img[0]->done_count == 2 && img[1]->done_count == 2);          /* nothing completed before the flip */
	flip();
	assert(img[0]->done_count == 3 && img[0]->last_done == 6 && img[1]->done_count == 3 && img[1]->last_done == 7);
	assert(!img[0]->failed && !img[1]->failed && scene_enabled() == 1);
	puts("superseded pending frame completes with the commit that shows the next image");

	/* 5. one frame in flight PER IMAGE: a second present before done fails that image alone. */
	present(img[2], 8);
	present(img[2], 9);
	assert(img[2]->failed && img[2]->reason == EBUSY && !img[0]->failed && !img[1]->failed);
	flip();
	present(img[0], 10); flip();
	assert(img[0]->last_done == 10);
	puts("second present on one image: failed(EBUSY) for that image only");

	/* 5b. the compositor's renderer was lost and replaced (ps5wl.c server_renderer_replace): the new renderer imports every image again. The old one is destroyed here (the console keeps it), so
	 * a texture left on it would be freed through a dead renderer (ASan). No gpud ticket is taken or released, no image fails, frames go on. Mutant: -DZCR_MUTANT_NO_REBIND. */
	{
		struct replace_arg a = { .replacement = wlr_vk_renderer_create_with_instance(instance, physical), .compositor = compositor };
		assert(a.replacement && a.replacement != renderer);
		const unsigned acq = acquires, rel = releases;
		on_server(replace_renderer_cb, &a);
		assert(acquires == acq && releases == rel);
		assert(!img[0]->failed && !img[1]->failed && img[2]->failed && img[2]->reason == EBUSY);
		present(img[0], 14); flip();
		assert(img[0]->last_done == 14 && !img[0]->failed);
		puts("renderer replaced: every image imported again, no ticket taken or released, frames go on");
	}

	/* 6. destroy with a present pending: no done, no failed, others unaffected. */
	present(img[1], 11);
	unsigned before_done = img[1]->done_count;
	ps5_zc_image_destroy(img[1]->obj); sync_client();
	flip();
	assert(img[1]->done_count == before_done && !img[1]->failed);
	free(img[1]); img[1] = NULL;
	present(img[0], 12); flip();
	assert(img[0]->last_done == 12 && releases == 1 && scene_nodes() == 2);
	puts("destroy with a pending present: dropped silently, ticket released, others fine");
	/* Check transition events before the larger image-cap test overwrites the short trace ring. */
	{
		extern void ps5_zc_scanout_trace_report(struct ps5_zc_scanout *);
		ps5_zc_scanout_trace_report(zc);
		assert(strstr(last_trace, "/P/") && strstr(last_trace, "/D/") &&
			strstr(last_trace, "/W/") && strstr(last_trace, "/S/"));
	}

	/* 7. fill to the limit (imported: img[0], img[2](failed, still imported) + new ones). */
	destroy_image(img[2]); img[2] = NULL;
	assert(releases == 2);
	unsigned live = 1;                                     /* img[0] */
	struct cimage *fill[MAX_IMAGES] = {0};
	unsigned nf = 0;
	while (live < MAX_IMAGES) {
		unsigned i = 2 + nf;
		fill[nf] = create_image(h[i], d[i]);
		assert(!fill[nf]->failed);
		nf++; live++;
	}
	assert(live == MAX_IMAGES && acquires - releases == MAX_IMAGES);
	unsigned acq_before = acquires;
	uint64_t over_handle = h[MAX_IMAGES + 1];
	struct cimage *over = create_image(over_handle, d[MAX_IMAGES + 1]);
	assert(over->failed && over->reason == EAGAIN);
	assert(acquires == acq_before);                                       /* raised before any acquire */
	printf("limit %u reached: the next create_image fails with 35 (EAGAIN) before any acquire\n", MAX_IMAGES);
	destroy_image(over);

	/* 8. transient: destroy one live image, the SAME handle now imports. */
	destroy_image(fill[0]); fill[0] = NULL;
	struct cimage *retry = create_image(over_handle, d[MAX_IMAGES + 1]);
	assert(!retry->failed);
	present(retry, 13); flip();
	assert(retry->last_done == 13);
	puts("after a destroy the same handle imports and presents (35 is transient)");

	/* 9. real refusals keep their errno and are not 35. */
	uint32_t forged[PS5_ZC_DESC_WORDS];
	memcpy(forged, d[2], sizeof(forged));
	forged[PS5_ZC_WIDTH] += 1;
	destroy_image(fill[1]); fill[1] = NULL;                                 /* room for one more */
	struct cimage *bad = create_image(h[2], forged);
	assert(bad->failed && bad->reason == EACCES);
	destroy_image(bad);
	struct cimage *unknown = create_image(0x7770002, d[2]);
	assert(unknown->failed && unknown->reason == ENOENT);
	destroy_image(unknown);
	puts("forged descriptor -> EACCES, unknown handle -> ENOENT (never 35)");

	/* 10b. A composited frame is answered at its commit, so the guest draws the next one while this render is still running; an image destroyed while the render may
	 * sample it is released when the render completes. Without that early answer the first assertion fails. */
	{
		present(img[0], 699); flip();
		unsigned d0 = retry->done_count;
		present(retry, 700);
		commit_only();
		assert(retry->done_count == d0 + 1 && retry->last_done == 700);     /* render still running */
		unsigned rel0 = releases;
		destroy_image(fill[4]); fill[4] = NULL;                            /* destroyed while the render is in flight */
		assert(releases == rel0);                                          /* its texture/buffer are kept until then */
		complete_render(hw_seq);
		assert(retry->done_count == d0 + 1);                               /* answered once */
		assert(releases == rel0 + 1);
		puts("done is sent at the commit, while the render runs; an image destroyed meanwhile is released when it completes");

		/* A render that was never reported done (failed wait): no proof, so the next frame waits for its own. */
		present(img[0], 701); commit_only();
		assert(img[0]->last_done == 701);
		d0 = retry->done_count;
		present(retry, 702); commit_only();                                /* 701's render has not completed */
		assert(retry->done_count == d0);
		complete_render(hw_seq);
		assert(retry->done_count == d0 + 1 && retry->last_done == 702);
		/* The same image again: the guest draws into what it shows. */
		present(retry, 703); commit_only();
		assert(retry->last_done == 702);
		complete_render(hw_seq);
		assert(retry->last_done == 703);
		/* A guest image on screen itself is read until the flip that replaces it, whatever that flip shows. */
		present(img[0], 704); commit_direct();
		assert(img[0]->last_done == 704);                                  /* our render buffer was on screen: the guest may draw */
		complete_render(hw_seq);                                           /* the direct flip */
		present(retry, 705); commit_only();
		assert(retry->last_done == 703);                                   /* img[0] is on screen */
		complete_render(hw_seq);
		assert(retry->last_done == 705);
		present(img[0], 706); commit_direct();
		complete_render(hw_seq);
		present(retry, 707); commit_direct();
		assert(retry->last_done == 705);                                   /* direct after direct: at the flip */
		complete_render(hw_seq);
		assert(retry->last_done == 707);
		present(img[0], 708); flip();
		assert(img[0]->last_done == 708);
		puts("not before the flip while a guest image is on screen, a render is unproven or the frame reuses its image");
	}
	/* 10c. the frame watchdog: a present nobody answered is reported once, with its present seq (the core's img_seq), until the frame completes; a younger one is not reported */
	{
		struct stall_arg a = {0};
		unsigned d0 = retry->done_count;

		present(retry, 710);
		a.now = stall_now_ns(); a.limit = 10ull * 1000000000ull;
		on_server(stall_cb, &a);
		assert(a.n == 0);
		a.now = stall_now_ns() + 1000000ull; a.limit = 0;
		on_server(stall_cb, &a);
		assert(a.n == 1);                                                   /* not composed yet: stage present-not-composed */
		on_server(stall_cb, &a);
		assert(a.n == 0);                                                   /* once per frame */
		commit_only(); complete_render(hw_seq);
		assert(retry->done_count == d0 + 1 && retry->last_done == 710);
		present(retry, 711);
		commit_only();                                                      /* composed, its render not complete: the other stage */
		a.now = stall_now_ns() + 1000000ull;
		on_server(stall_cb, &a);
		assert(a.n == 1);                                                   /* a new frame is reported again */
		complete_render(hw_seq);
		assert(retry->last_done == 711);
		puts("frame watchdog: an unanswered present is reported once per frame with its stage");
	}
	/* trace: the ring and counters describe the sequence the test just ran (the next field report). */
	{
		extern void ps5_zc_scanout_trace_report(struct ps5_zc_scanout *);
		last_trace[0] = 0;
		ps5_zc_scanout_trace_report(zc);
		assert(strstr(last_trace, "zc-trace 15s") && strstr(last_trace, "presents=") &&
			strstr(last_trace, "/C/"));
		printf("trace line: %.200s...\n", last_trace);
	}
	/* 10d. The guest is powered off: its last image goes, with or without an upload waiting for the next frame, and nothing is drawn any more. */
	for (unsigned upload = 0; upload < 2; upload++) {
		uint64_t last_handle;
		uint32_t last_desc[PS5_ZC_DESC_WORDS];
		make_export(&last_handle, last_desc);
		watched_window = table[table_n - 1].window;
		struct cimage *last = create_image(last_handle, last_desc);
		assert(!last->failed && watched_memory);
		present(last, 720);
		on_server(draw_shown, NULL);
		flip();
		assert(last->last_done == 720);
		if (upload) on_server(upload_pixels, NULL);
		destroy_image(last);
		assert(!watched_memory);
		watched_window = NULL;
		printf("the last image's memory is freed with it, no frame needed%s\n", upload ? ", an upload waiting" : "");
	}
	on_server(drop_drawing, NULL);
#if PS5WL_DISPLAY_PIPE
	/* 11. display-pipe: the real hooks in zc_scanout.c (present entry, superseded/failed/dropped, commit listener, done) with the
	 * backend/ps5wl hooks driven around them on short real sleeps; every stage must be recorded with at least its sleep. */
	{
		pdisp_reset_at(pdisp_now());
		const unsigned N = 5;
		for (unsigned i = 0; i < N; i++) {
			usleep(2000);
			present(i & 1 ? retry : img[0], 100 + i);
			usleep(3000);
			pd_frame(i == 3);                                      /* frame 103: no backend event, the idle callback */
		}
		const struct pdisp_stats *ps = pdisp_stats();
		assert(ps->neg_stamps == 0 && ps->zc_done_unmatched == 0 && ps->zc_dropped == 0 && ps->flip_lost == 0 && ps->flip_mismatch == 0);
		assert(ps->zc_present[0] == N && ps->zc_present[1] == 0 && ps->zc_done[0] == N && ps->zc_done[1] == 0);
		assert(ps->zc_done_ev[PDISP_EV_FLIP_READY] == N - 1 && ps->zc_done_ev[PDISP_EV_IDLE] == 1);
		assert(ps->ev[PDISP_EV_FLIP_READY] == N - 1 && ps->ev[PDISP_EV_IDLE] == 1 && ps->flips == N && ps->flips_composed == N);
		assert(ps->composed[PDISP_EV_FLIP_READY] == N - 1 && ps->composed[PDISP_EV_IDLE] == 1 && ps->commit_outside_frame == 0);
		assert(ps->recv_event.n == N && ps->event_render.n == N && ps->render.n == N && ps->render_cpu.n == N && ps->render_wait.n == N &&
			ps->render_done.n == N && ps->recv_done.n == N && ps->done_flip.n == N && ps->stamp_handled.n == N && ps->flip_lag.n == N);
		/* every stage lasted at least the time the driver slept in it (a log2 bucket below that is a wrong stamp) */
		assert(pd_below(&ps->recv_event, 3000) == 0 && pd_below(&ps->event_render, 500) == 0 && pd_below(&ps->render, 4000) == 0);
		assert(pd_below(&ps->recv_done, 9000) == 0 && pd_below(&ps->done_flip, 6000) == 0 && pd_below(&ps->stamp_handled, 2000) == 0);
		assert(pd_below(&ps->render_done, 2000) == 0);
		assert(ps->recv_done.max_us < 5000000 && ps->render.max_us < 5000000);
		/* two frames pending at one commit: the older image's frame is superseded and both complete */
		present(retry, 300); present(img[0], 301);
		pd_frame(false);
		assert(ps->zc_superseded == 1 && ps->zc_done[0] == N + 2 && ps->flips_composed == N + 1 && ps->neg_stamps == 0);
		/* a second present on one image fails it (EBUSY): present failed + its pending frame dropped; destroy with a pending present: dropped */
		present(fill[2], 400); present(fill[2], 401);
		assert(ps->zc_present_failed == 1 && ps->zc_dropped == 1);
		present(fill[3], 500);
		destroy_image(fill[3]); fill[3] = NULL;
		assert(ps->zc_dropped == 2 && ps->zc_done_unmatched == 0);
		pd_n = 0;
		pdisp_report_at(pdisp_now(), true);
		assert(pd_n >= 9);
		for (unsigned i = 0; i < pd_n; i++) assert(strlen(pd_lines[i]) < 400);
		assert(pd_line("display-pipe loop") && pd_line("display-pipe zc presents=9(3d=0 dumb=9) done=7(3d=0 dumb=7)") &&
			pd_line("display-pipe zc-stage") && pd_line("display-pipe zc-flip") && pd_line("display-pipe ring last=7"));
		assert(pd_line("[100 0 F ") && pd_line("[103 0 I ") && pd_line("[300 0 F ") && pd_line("[301 0 F "));
		puts("display-pipe: stages, counts by kind/event, superseded/failed/dropped and the ring recorded through the real hooks");
		for (unsigned i = 0; i < pd_n; i++) printf("  %s\n", pd_lines[i]);
	}
#endif
	/* Match the real client: a surface with reusable SHM, a bare commit
	 * alongside cached ZC, then another SHM commit reusing the texture. */
	{
		bool yes = true, no = false;
		struct wl_surface *surface = wl_compositor_create_surface(wl_compositor);
		int fd = memfd_create("scanout-shm", MFD_CLOEXEC);
		assert(fd >= 0 && ftruncate(fd, 64 * 64 * 4) == 0);
		struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, 64 * 64 * 4);
		close(fd);
		struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, 64, 64,
			64 * 4, WL_SHM_FORMAT_XRGB8888);
		wl_shm_pool_destroy(pool);
		wl_surface_commit(surface);
		sync_client();
		present(retry, 800); flip();
		on_server(assert_guest_shm_shown, &no);
		guest_attach(surface, buffer); flip();
		on_server(assert_guest_shm_shown, &yes);
		unsigned acquired = acquires, done = retry->done_count;
		present(retry, 801);
		wl_surface_commit(surface); sync_client(); flip();
		on_server(assert_guest_shm_shown, &no);
		assert(acquires == acquired && retry->done_count == done + 1);
		present(retry, 802);
		guest_attach(surface, buffer); flip();
		on_server(assert_shm_uploaded_in_place, NULL);
		on_server(assert_guest_shm_shown, &yes);
		assert(retry->done_count == done + 2 && retry->last_done == 802);
		present(retry, 803);
		guest_attach(surface, NULL); flip();
		on_server(assert_guest_shm_shown, &no);
		wl_buffer_destroy(buffer);
		wl_surface_destroy(surface);
		sync_client();
		present(retry, 804); flip();
		assert(retry->last_done == 804 && acquires == acquired);
		puts("SHM -> cached ZC -> SHM: the currently presented buffer wins, without reimport or early done");
	}
	assert(guest_present_calls > 0);
	/* Nothing is shown any more (the GPU is lost for good): the present that waits and every later image are answered at once. */
	{
		unsigned acquired = acquires;
		present(retry, 900);
		on_server(off_cb, NULL);
		sync_client();
		assert(retry->failed && retry->reason == ENODEV && img[0]->failed && img[0]->reason == ENODEV);
		struct cimage *late = create_image(h[2], d[2]);
		assert(late->failed && late->reason == ENODEV && acquires == acquired);
		destroy_image(late);
		puts("display off: the waiting present and later images fail at once");
	}
	/* 10. tear down: every ticket released, no node left. */
	destroy_image(retry); destroy_image(img[0]);
	for (unsigned i = 0; i < MAX_IMAGES; i++) if (fill[i]) destroy_image(fill[i]);
	assert(acquires == releases);
	assert(scene_nodes() == 0);
	printf("tickets balanced: %u acquired, %u released; scene empty\n", acquires, releases);

	wl_display_disconnect(client);
	server_stop = true;
	{ char b = 1; (void)!write(run_fd[1], &b, 1); }
	pthread_join(server_thread, NULL);
	puts("ZC_SCANOUT_HOST PASS");
	return 0;
}
