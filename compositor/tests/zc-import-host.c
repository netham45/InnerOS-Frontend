/* Native test of the compositor's zero-copy importer logic (host, ASan):
 *   Zink (the pinned, patched Mesa built for the host over lavapipe) renders a
 *   guest-style CLEAR into a SCANOUT-hinted GL texture on a (fake) direct-pool
 *   slice and exports it through Mesa GL interop;
 *   the exported descriptor passes the compositor's ps5_zc_desc_check;
 *   the patched wlroots Vulkan renderer (patch 0010, on a SEPARATE VkDevice of
 *   the same driver) imports that memory as a sampled texture and a render
 *   pass draws it into a host-memory target, read back and compared.
 * Lavapipe is only the host test driver; the PS5 path uses RADV. The SDK
 * direct mapping (sceKernelMapDirectMemory) is replaced by the slice's own
 * address; everything else is the production code. */
#define _GNU_SOURCE
#define GL_GLEXT_PROTOTYPES 1
#include <assert.h>
#include <dlfcn.h>
#include <drm_fourcc.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/mesa_glinterop.h>
#include <vulkan/vulkan.h>
#include <wayland-server-core.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/pass.h>
#include <wlr/render/vulkan.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/util/log.h>
#include <ps5wl_vulkan.h>
#include "ps5wl_venus_direct.h"
#include "zc_desc.h"
#include "ps5_dumb_scanout_wire.h"

#define W 1920u
#define H 1080u

static PFN_vkGetInstanceProcAddr icd_proc;
static VkInstance instance;
void *ps5wl_vulkan_symbol(const char *name) {
	if (strcmp(name, "vkGetInstanceProcAddr") == 0) return (void *)icd_proc;
	return (void *)icd_proc(instance, name);
}

/* The executable exports Zink resolves by dlsym (same names as gpud). */
static atomic_bool wanted;
static unsigned live_slices;
int ps5wl_scanout_wanted(void) { return atomic_load(&wanted); }
int ps5wl_venus_ready(void) { return 1; }
int ps5wl_venus_alloc(size_t bytes, size_t alignment, struct ps5wl_venus_allocation *out) {
	void *p = NULL;
	size_t span = (bytes + 0x3fff) & ~(size_t)0x3fff;
	if (alignment < 0x4000) alignment = 0x4000;
	if (posix_memalign(&p, alignment, span)) return -1;
	memset(p, 0xa5, span);
	out->address = p; out->span = span; out->physical = (uint64_t)(uintptr_t)p;
	live_slices++;
	return 0;
}
void ps5wl_venus_free(struct ps5wl_venus_allocation *a) { free(a->address); a->address = NULL; live_slices--; }

struct export_payload { uint32_t words[23]; void *ticket; };

/* The compositor's wlr_buffer over the exported memory (what zc_scanout.c builds). */
struct zc_buffer { struct wlr_buffer base; struct wlr_host_memory_attributes host; };
static void zc_destroy(struct wlr_buffer *base) {
	struct zc_buffer *b = wl_container_of(base, b, base);
	wlr_buffer_finish(base);
	free(b);
}
static bool zc_host(struct wlr_buffer *base, struct wlr_host_memory_attributes *a) {
	struct zc_buffer *b = (struct zc_buffer *)((char *)base - offsetof(struct zc_buffer, base));
	*a = b->host;
	return true;
}
static const struct wlr_buffer_impl zc_impl = {.destroy = zc_destroy, .get_host_memory = zc_host};

/* Host-memory render target (the compositor's VideoOut buffer stand-in). */
struct target { struct wlr_buffer base; void *data; size_t size; };
static void target_destroy(struct wlr_buffer *base) {
	struct target *t = wl_container_of(base, t, base);
	wlr_buffer_finish(base);
	free(t->data);
	free(t);
}
static bool target_host(struct wlr_buffer *base, struct wlr_host_memory_attributes *a) {
	struct target *t = (struct target *)((char *)base - offsetof(struct target, base));
	*a = (struct wlr_host_memory_attributes){.data = t->data, .size = t->size,
		.format = DRM_FORMAT_XRGB8888, .scanout = true};
	return true;
}
static const struct wlr_buffer_impl target_impl = {.destroy = target_destroy, .get_host_memory = target_host};

static GLuint clear_texture_with_hint(float r, float g, float b, EGLDisplay dpy, EGLContext ctx,
		struct export_payload *out) {
	GLuint tex;
	atomic_store(&wanted, true);
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, W, H);
	/* gpud's virgl_scanout_prepare: finalize inside the hint window. */
	struct export_payload q;
	struct mesa_glinterop_export_in in = {.version = MESA_GLINTEROP_EXPORT_IN_VERSION,
		.target = GL_TEXTURE_2D, .obj = tex, .access = MESA_GLINTEROP_ACCESS_READ_ONLY,
		.out_driver_data_size = sizeof(q), .out_driver_data = &q};
	struct mesa_glinterop_export_out ex = {.version = MESA_GLINTEROP_EXPORT_OUT_VERSION};
	memset(&q, 0, sizeof(q));
	assert(MesaGLInteropEGLExportObject(dpy, ctx, &in, &ex) == MESA_GLINTEROP_SUCCESS && q.ticket);
	void (*release)(void *) = dlsym(RTLD_DEFAULT, "ps5wl_mesa_scanout_release");
	assert(release);
	release(q.ticket);
	atomic_store(&wanted, false);
	glBindTexture(GL_TEXTURE_2D, 0);
	GLuint fbo;
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
	glClearColor(r, g, b, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glFinish();
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glDeleteFramebuffers(1, &fbo);
	/* The real export (a second ticket), as SCANOUT_EXPORT takes. */
	memset(out, 0, sizeof(*out));
	in.out_driver_data = out;
	ex.version = MESA_GLINTEROP_EXPORT_OUT_VERSION;
	assert(MesaGLInteropEGLExportObject(dpy, ctx, &in, &ex) == MESA_GLINTEROP_SUCCESS && out->ticket);
	return tex;
}

static const unsigned char *expect_exact; /* when set: every XRGB readback pixel must equal this image */
static void render_and_check(struct wlr_renderer *gpu, struct wlr_texture *texture,
		struct wlr_buffer *target, unsigned char expect[3], const char *what) {
	struct wlr_color_transform *linear = wlr_color_transform_init_linear_to_inverse_eotf(
		WLR_COLOR_TRANSFER_FUNCTION_EXT_LINEAR);
	struct wlr_render_pass *pass = wlr_renderer_begin_buffer_pass(gpu, target,
		&(struct wlr_buffer_pass_options){.color_transform = linear});
	assert(pass);
	wlr_render_pass_add_rect(pass, &(struct wlr_render_rect_options){
		.box = {0, 0, W, H}, .color = {0, 0, 0, 1}, .blend_mode = WLR_RENDER_BLEND_MODE_NONE});
	wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
		.texture = texture, .dst_box = {0, 0, W, H}, .filter_mode = WLR_SCALE_FILTER_NEAREST,
		.blend_mode = WLR_RENDER_BLEND_MODE_NONE,
		.transfer_function = WLR_COLOR_TRANSFER_FUNCTION_EXT_LINEAR});
	assert(wlr_render_pass_submit(pass));
	/* host-memory passes are submitted without a CPU wait: complete the render before the readback */
	assert(wlr_vk_renderer_host_wait(gpu, wlr_vk_renderer_host_submit_point(gpu), 2000000000ull));
	wlr_color_transform_unref(linear);
	struct wlr_texture *readback = wlr_texture_from_buffer(gpu, target);
	assert(readback);
	unsigned char *pixels = malloc((size_t)W * H * 4);
	assert(pixels && wlr_texture_read_pixels(readback, &(struct wlr_texture_read_pixels_options){
		.data = pixels, .format = DRM_FORMAT_XRGB8888, .stride = W * 4}));
	wlr_texture_destroy(readback);
	size_t bad = 0;
	if (expect_exact) {
		for (size_t i = 0; i < (size_t)W * H; i++)
			for (unsigned c = 0; c < 3; c++)
				if (pixels[i * 4 + c] != expect_exact[i * 4 + c]) {
					if (bad < 4) fprintf(stderr, "pixel %zu ch %u got %u want %u\n", i, c, pixels[i * 4 + c], expect_exact[i * 4 + c]);
					bad++;
				}
	} else
	for (size_t i = 0; i < (size_t)W * H; i++)
		for (unsigned c = 0; c < 3; c++) {
			/* XRGB memory order: B, G, R. */
			int d = abs((int)pixels[i * 4 + c] - (int)expect[2 - c]);
			if (d > 1) { if (bad < 4) fprintf(stderr, "pixel %zu ch %u got %u want %u\n", i, c, pixels[i * 4 + c], expect[2 - c]); bad++; }
		}
	free(pixels);
	printf("%s: %u pixels, mismatches=%zu\n", what, W * H, bad);
	assert(bad == 0);
}

int main(void) {
	setvbuf(stdout, NULL, _IONBF, 0);
	wlr_log_init(WLR_INFO, NULL);
	void *library = dlopen(getenv("PS5WL_VULKAN_LIBRARY"), RTLD_NOW | RTLD_LOCAL);
	assert(library);
	icd_proc = (PFN_vkGetInstanceProcAddr)dlsym(library, "vk_icdGetInstanceProcAddr");
	assert(icd_proc);
	VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
	VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
	assert(vkCreateInstance(&info, NULL, &instance) == VK_SUCCESS);
	uint32_t count = 1;
	VkPhysicalDevice physical;
	assert(vkEnumeratePhysicalDevices(instance, &count, &physical) == VK_SUCCESS && count == 1);
	struct wlr_renderer *gpu = wlr_vk_renderer_create_with_instance(instance, physical);
	assert(gpu);

	setenv("EGL_PLATFORM", "surfaceless", 0);
	PFNEGLGETPLATFORMDISPLAYEXTPROC get_display =
		(PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
	EGLDisplay dpy = get_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
	EGLint major, minor;
	assert(eglInitialize(dpy, &major, &minor));
	eglBindAPI(EGL_OPENGL_API);
	const EGLint attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 3,
		EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
	EGLContext ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs);
	assert(ctx != EGL_NO_CONTEXT && eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));

	struct export_payload payload;
	GLuint tex = clear_texture_with_hint(0, 1, 0, dpy, ctx, &payload);
	assert(live_slices == 1);
	uint32_t desc[PS5_ZC_DESC_WORDS];
	memcpy(desc, payload.words, sizeof(desc));
	if (desc[PS5_ZC_ALIGNMENT] < 0x4000) desc[PS5_ZC_ALIGNMENT] = 0x10000; /* lavapipe reports 256 B */
	unsigned bad = ps5_zc_desc_check(desc, W, H);
	printf("descriptor check reason=%u format=%u usage=%#x flags=%#x\n", bad,
		desc[PS5_ZC_FORMAT], desc[PS5_ZC_USAGE], desc[PS5_ZC_FLAGS]);
	assert(bad == 0);

	/* zc_scanout.c's host attributes, with the slice address in place of the SDK mapping. */
	struct zc_buffer *buffer = calloc(1, sizeof(*buffer));
	assert(buffer);
	void *mapped = (void *)(uintptr_t)ps5_zc_words64(desc + PS5_ZC_PHYS);
	buffer->host = (struct wlr_host_memory_attributes){
		.data = mapped, .size = (size_t)ps5_zc_words64(desc + PS5_ZC_EXTENT),
		.format = desc[PS5_ZC_FORMAT] == VK_FORMAT_R8G8B8A8_UNORM ? DRM_FORMAT_XBGR8888 : DRM_FORMAT_XRGB8888,
		.sampled_image = true,
		.vk_format = desc[PS5_ZC_FORMAT], .vk_usage = desc[PS5_ZC_USAGE],
		.vk_flags = desc[PS5_ZC_FLAGS], .vk_tiling = desc[PS5_ZC_TILING],
		.depth = desc[PS5_ZC_DEPTH], .mip_levels = desc[PS5_ZC_MIPS],
		.array_layers = desc[PS5_ZC_LAYERS], .samples = desc[PS5_ZC_SAMPLES],
		.modifier = ps5_zc_words64(desc + PS5_ZC_MODIFIER), .planes = desc[PS5_ZC_PLANES],
		.plane0_stride = desc[PS5_ZC_PLANE0_STRIDE], .plane0_offset = desc[PS5_ZC_PLANE0_OFFSET],
	};
	wlr_buffer_init(&buffer->base, &zc_impl, W, H);
	struct wlr_texture *texture = wlr_texture_from_buffer(gpu, &buffer->base);
	printf("wlroots import of the exported image: %s\n", texture ? "OK" : "REFUSED");
	assert(texture);

	struct target *target = calloc(1, sizeof(*target));
	assert(target);
	target->size = ((size_t)W * H * 8 + 1048576 + 16383) & ~(size_t)16383;
	assert(posix_memalign(&target->data, 16384, target->size) == 0);
	memset(target->data, 0xa5, target->size);
	wlr_buffer_init(&target->base, &target_impl, W, H);

	unsigned char green[3] = {0, 255, 0}, red[3] = {255, 0, 0};
	render_and_check(gpu, texture, &target->base, green, "wlroots samples the Zink-rendered green frame");
	/* Next frame on the same texture: no re-export, no re-import. */
	{
		GLuint fbo;
		glGenFramebuffers(1, &fbo);
		glBindFramebuffer(GL_FRAMEBUFFER, fbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
		glClearColor(1, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		glFinish();
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		glDeleteFramebuffers(1, &fbo);
	}
	render_and_check(gpu, texture, &target->base, red, "same import samples the next frame (red)");

	wlr_texture_destroy(texture);
	wlr_buffer_drop(&buffer->base);

	/* Dumb (2D) scanout: the guest CPU's pixels in a window gpud mapped over guest
	 * RAM, shown as a LINEAR host-memory image at the guest's stride. The
	 * descriptor is the one gpud builds (ps5wl_dumb_desc_fill); the host
	 * attributes are zc_scanout.c's dumb branch; the window address is a plain
	 * aligned allocation. A non-uniform picture proves the stride, not just a fill. */
	{
		const uint32_t stride = W * 4;
		const size_t window = ((size_t)stride * H + 0x3fff) & ~(size_t)0x3fff;
		unsigned char *win = NULL, *want = malloc((size_t)W * H * 4);
		assert(want && posix_memalign((void **)&win, 16384, window) == 0);
		memset(win, 0x5a, window);
		for (uint32_t y = 0; y < H; y++)
			for (uint32_t x = 0; x < W; x++) {
				unsigned char *px = win + (size_t)y * stride + (size_t)x * 4;
				px[0] = x & 255; px[1] = y & 255; px[2] = (x + y) & 255; px[3] = 255;
				memcpy(want + ((size_t)y * W + x) * 4, px, 4);
			}
		uint32_t dd[PS5_ZC_DESC_WORDS];
		ps5wl_dumb_desc_fill(dd, (uint64_t)(uintptr_t)win, window, W, H, stride, 1);
		unsigned dbad = ps5_zc_desc_check_dumb(dd, W, H);
		printf("dumb descriptor check reason=%u\n", dbad);
		assert(dbad == 0 && ps5_zc_desc_is_dumb(dd) && ps5_zc_desc_check(dd, W, H) != 0);
		uint32_t short_stride[PS5_ZC_DESC_WORDS];
		memcpy(short_stride, dd, sizeof(dd));
		short_stride[PS5_ZC_PLANE0_STRIDE] = W * 4 - 4;
		assert(ps5_zc_desc_check_dumb(short_stride, W, H) != 0);       /* stride below width*4 refused */
		uint32_t tiny_extent[PS5_ZC_DESC_WORDS];
		memcpy(tiny_extent, dd, sizeof(dd));
		tiny_extent[PS5_ZC_EXTENT] = 0x4000; tiny_extent[PS5_ZC_EXTENT + 1] = 0;
		assert(ps5_zc_desc_check_dumb(tiny_extent, W, H) != 0);        /* window shorter than the picture refused */
		struct zc_buffer *db = calloc(1, sizeof(*db));
		assert(db);
		db->host = (struct wlr_host_memory_attributes){
			.data = win, .size = window,
			.format = DRM_FORMAT_XRGB8888, .sampled_image = true,
			.vk_format = dd[PS5_ZC_FORMAT], .vk_usage = dd[PS5_ZC_USAGE],
			.vk_flags = dd[PS5_ZC_FLAGS], .vk_tiling = dd[PS5_ZC_TILING],
			.depth = 1, .mip_levels = 1, .array_layers = 1, .samples = 1,
			.modifier = ps5_zc_words64(dd + PS5_ZC_MODIFIER), .planes = 1,
			.plane0_stride = dd[PS5_ZC_PLANE0_STRIDE], .plane0_offset = dd[PS5_ZC_PLANE0_OFFSET],
		};
		wlr_buffer_init(&db->base, &zc_impl, W, H);
		struct wlr_texture *dtex = wlr_texture_from_buffer(gpu, &db->base);
		printf("wlroots import of the LINEAR dumb window: %s\n", dtex ? "OK" : "REFUSED");
		assert(dtex);
		unsigned char *saved = (unsigned char *)expect_exact;
		expect_exact = want;
		render_and_check(gpu, dtex, &target->base, NULL, "wlroots samples the guest's CPU-drawn pixels at its stride");
		/* The guest redraws in place: the same import shows the new frame (no copy, no re-import). */
		for (uint32_t y = 0; y < H; y++)
			for (uint32_t x = 0; x < W; x++) {
				unsigned char *px = win + (size_t)y * stride + (size_t)x * 4;
				px[0] = (x * 3) & 255; px[1] = (y * 5) & 255; px[2] = (x ^ y) & 255;
				memcpy(want + ((size_t)y * W + x) * 4, px, 4);
			}
		render_and_check(gpu, dtex, &target->base, NULL, "same import shows the guest's next frame");
		expect_exact = saved;
		/* A stride the GPU's linear row pitch cannot honor is refused, never repacked. */
		struct zc_buffer *wrong = calloc(1, sizeof(*wrong));
		assert(wrong);
		wrong->host = db->host;
		wrong->host.plane0_stride = stride + 4;
		wlr_buffer_init(&wrong->base, &zc_impl, W, H);
		struct wlr_texture *wtex = wlr_texture_from_buffer(gpu, &wrong->base);
		printf("wlroots import with a mismatched stride: %s\n", wtex ? "ACCEPTED" : "REFUSED");
		assert(!wtex);
		wlr_buffer_drop(&wrong->base);
		wlr_texture_destroy(dtex);
		wlr_buffer_drop(&db->base);
		free(win);
		free(want);
	}
	wlr_buffer_drop(&target->base);
	void (*release)(void *) = dlsym(RTLD_DEFAULT, "ps5wl_mesa_scanout_release");
	release(payload.ticket);
	glDeleteTextures(1, &tex);
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(dpy, ctx);
	wlr_renderer_destroy(gpu);
	printf("slices after teardown=%u\n", live_slices);
	assert(live_slices == 0);
	puts("ZC_IMPORT_HOST PASS");
	return 0;
}
