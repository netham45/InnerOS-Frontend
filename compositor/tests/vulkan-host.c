#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <dlfcn.h>
#include <drm_fourcc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include <wayland-server-core.h>
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/drm_format_set.h>
#include "render/wlr_renderer.h"
#include <wlr/render/pass.h>
#include <wlr/render/pixman.h>
#include <wlr/render/vulkan.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_shm.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/util/log.h>
#include <ps5wl_vulkan.h>

#include "ps5.h"
static PFN_vkGetInstanceProcAddr icd_proc;
static VkInstance instance;
void *ps5wl_vulkan_symbol(const char *name) {
	if (strcmp(name, "vkGetInstanceProcAddr") == 0) return (void *)icd_proc;
	return (void *)icd_proc(instance, name);
}

struct test_buffer {
	struct wlr_buffer base;
	struct wlr_host_memory_attributes host;
};
static void buffer_destroy(struct wlr_buffer *base) {
	struct test_buffer *buffer = wl_container_of(base, buffer, base);
	wlr_buffer_finish(base); /* Imported Vulkan memory is released before malloc. */
	free(buffer->host.data);
	free(buffer);
}
static bool get_host(struct wlr_buffer *base, struct wlr_host_memory_attributes *attrs) {
	struct test_buffer *buffer = wl_container_of(base, buffer, base);
	*attrs = buffer->host;
	return true;
}
static bool get_data(struct wlr_buffer *base, uint32_t flags, void **data,
		uint32_t *format, size_t *stride) {
	struct test_buffer *buffer = wl_container_of(base, buffer, base);
	(void)flags;
	*data = buffer->host.data;
	*format = buffer->host.format;
	*stride = base->width * 4;
	return true;
}
static void end_data(struct wlr_buffer *base) { (void)base; }
static const struct wlr_buffer_impl host_impl = {
	.destroy = buffer_destroy, .get_host_memory = get_host,
};
static const struct wlr_buffer_impl cpu_impl = {
	.destroy = buffer_destroy, .begin_data_ptr_access = get_data,
	.end_data_ptr_access = end_data,
};
static struct wlr_buffer *new_buffer(int width, int height, uint32_t format, bool host) {
	struct test_buffer *buffer = calloc(1, sizeof(*buffer));
	assert(buffer);
	/* Deliberately generous allocation: optimal tiling is opaque to allocator.
	 * Renderer must reject undersized allocations rather than writing past them. */
	buffer->host.size = ((size_t)width * height * 8 + 1048576 + 16383) & ~(size_t)16383;
	assert(posix_memalign(&buffer->host.data, 16384, buffer->host.size) == 0);
	memset(buffer->host.data, 0xA5, buffer->host.size);
	buffer->host.format = format;
	wlr_buffer_init(&buffer->base, host ? &host_impl : &cpu_impl, width, height);
	return &buffer->base;
}
static struct wlr_buffer *allocate(struct wlr_allocator *allocator,
		int width, int height, const struct wlr_drm_format *format) {
	return new_buffer(width, height, format->format,
		allocator->buffer_caps & WLR_BUFFER_CAP_HOST_MEMORY);
}
static void destroy_allocator(struct wlr_allocator *allocator) { (void)allocator; }
static const struct wlr_allocator_interface allocator_impl = {
	.create_buffer = allocate, .destroy = destroy_allocator,
};

static void draw(struct wlr_renderer *renderer, struct wlr_buffer *buffer,
		struct wlr_texture *texture, unsigned frame, bool linear) {
	struct wlr_color_transform *transform = linear ?
		wlr_color_transform_init_linear_to_inverse_eotf(WLR_COLOR_TRANSFER_FUNCTION_EXT_LINEAR) : NULL;
	struct wlr_buffer_pass_options opts = { .color_transform = transform };
	struct wlr_render_pass *pass = wlr_renderer_begin_buffer_pass(renderer, buffer, &opts);
	assert(pass);
	wlr_render_pass_add_rect(pass, &(struct wlr_render_rect_options){
		.box = { 0, 0, buffer->width, buffer->height },
		.color = { 0, 0, 1, 1 }, .blend_mode = WLR_RENDER_BLEND_MODE_NONE,
	});
	pixman_region32_t clip;
	pixman_region32_init_rect(&clip, 17, 11, 271, 203);
	pixman_region32_union_rect(&clip, &clip, 0, 0, 29, 37);
	wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
		.texture = texture, .dst_box = { 13 + frame * 3, 7 + frame, 128, 128 },
		.transform = frame % 8, .clip = &clip, .filter_mode = WLR_SCALE_FILTER_NEAREST,
		.transfer_function = linear ? WLR_COLOR_TRANSFER_FUNCTION_EXT_LINEAR : WLR_COLOR_TRANSFER_FUNCTION_GAMMA22,
		.blend_mode = WLR_RENDER_BLEND_MODE_NONE,
	});
	wlr_render_pass_add_rect(pass, &(struct wlr_render_rect_options){
		.box = { 193 - frame, 43 + frame * 2, 51, 37 }, .clip = &clip,
		.color = { linear ? 0.5f : 1, 0, 0, linear ? 0.5f : 1 },
	});
	pixman_region32_fini(&clip);
	assert(wlr_render_pass_submit(pass));
	/* The renderer submits host-memory targets without a CPU wait: complete the render before anything reads the target. */
	if (wlr_renderer_is_vk(renderer))
		assert(wlr_vk_renderer_host_wait(renderer, wlr_vk_renderer_host_submit_point(renderer), 2000000000ull));
	wlr_color_transform_unref(transform);
}
static unsigned compare(struct wlr_renderer *gpu, struct wlr_buffer *gb,
		struct wlr_renderer *cpu, struct wlr_buffer *cb) {
	size_t size = (size_t)gb->width * gb->height * 4;
	unsigned char *images[2] = { malloc(size), malloc(size) };
	assert(images[0] && images[1]);
	struct wlr_renderer *renderers[] = { gpu, cpu };
	struct wlr_buffer *buffers[] = { gb, cb };
	for (unsigned i = 0; i < 2; i++) {
		struct wlr_texture *texture = wlr_texture_from_buffer(renderers[i], buffers[i]);
		assert(texture);
		assert(wlr_texture_read_pixels(texture, &(struct wlr_texture_read_pixels_options){
			.data = images[i], .format = DRM_FORMAT_XRGB8888, .stride = gb->width * 4,
		}));
		wlr_texture_destroy(texture);
	}
	unsigned worst = 0;
	for (size_t i = 0; i < size; i++) {
		if (i % 4 == 3) continue; /* XRGB alpha is undefined. */
		unsigned error = abs((int)images[0][i] - images[1][i]);
		if (error > worst) worst = error;
		if (error > 2) {
			fprintf(stderr, "pixel %zu channel %zu: Vulkan=%u pixman=%u\n", i / 4, i % 4, images[0][i], images[1][i]);
			abort();
		}
	}
	free(images[0]); free(images[1]);
	return worst;
}
int main(int argc, char **argv) {
	bool serve = argc == 3 && strcmp(argv[1], "--serve") == 0;
	bool serve_cpu = serve && strcmp(argv[2], "pixman") == 0;
	wlr_log_init(WLR_INFO, NULL);
	assert(strcmp(getenv("PS5WL_NO_EXTERNAL_FD"), "true") == 0);
	void *library = dlopen(getenv("PS5WL_VULKAN_LIBRARY"), RTLD_NOW | RTLD_LOCAL);
	assert(library);
	icd_proc = (PFN_vkGetInstanceProcAddr)dlsym(library, "vk_icdGetInstanceProcAddr");
	assert(icd_proc);
	VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
	VkInstanceCreateInfo info = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
	assert(vkCreateInstance(&info, NULL, &instance) == VK_SUCCESS);
	uint32_t count = 1;
	VkPhysicalDevice physical;
	assert(vkEnumeratePhysicalDevices(instance, &count, &physical) == VK_SUCCESS && count == 1);
	uint32_t n = 0;
	assert(vkEnumerateDeviceExtensionProperties(physical, NULL, &n, NULL) == VK_SUCCESS);
	VkExtensionProperties *extensions = calloc(n, sizeof(*extensions));
	assert(extensions && vkEnumerateDeviceExtensionProperties(physical, NULL, &n, extensions) == VK_SUCCESS);
	const char *masked[] = { VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
		VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
		VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME };
	for (unsigned i = 0; i < n; i++) for (unsigned j = 0; j < 5; j++) assert(strcmp(extensions[i].extensionName, masked[j]) != 0);
	free(extensions);
	struct wlr_renderer *gpu = wlr_vk_renderer_create_with_instance(instance, physical);
	struct wlr_renderer *cpu = wlr_pixman_renderer_create();
	assert(gpu && cpu);
	assert(wlr_renderer_get_drm_fd(gpu) == -1);
	assert((gpu->render_buffer_caps & WLR_BUFFER_CAP_HOST_MEMORY) && !(gpu->render_buffer_caps & WLR_BUFFER_CAP_DMABUF));
	struct wl_display *display = wl_display_create();
	struct wlr_backend *backend = wlr_headless_backend_create(wl_display_get_event_loop(display));
	struct wlr_output *output = wlr_headless_add_output(backend, 320, 240);
	struct wlr_allocator allocator;
	wlr_allocator_init(&allocator, &allocator_impl,
		serve_cpu ? WLR_BUFFER_CAP_DATA_PTR : WLR_BUFFER_CAP_HOST_MEMORY);
	assert(wlr_output_init_render(output, &allocator, serve_cpu ? cpu : gpu));
	assert(wlr_backend_start(backend));
	struct wlr_output_state state;
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, true);
	assert(wlr_output_commit_state(output, &state));
	wlr_output_state_finish(&state);
	uint32_t pixels[64 * 64];
	for (unsigned y = 0; y < 64; y++) for (unsigned x = 0; x < 64; x++)
		pixels[y * 64 + x] = 0xFF000000u | ((x * 255 / 63) << 16) | ((y * 255 / 63) << 8) | ((x ^ y) * 255 / 63);
	struct wlr_texture *textures[] = {
		wlr_texture_from_pixels(gpu, DRM_FORMAT_XRGB8888, 256, 64, 64, pixels),
		wlr_texture_from_pixels(cpu, DRM_FORMAT_XRGB8888, 256, 64, 64, pixels),
	};
	assert(textures[0] && textures[1]);
	unsigned worst = 0;
	if (serve) {
		struct wlr_renderer *renderer = serve_cpu ? cpu : gpu;
		assert(wlr_shm_create_with_renderer(display, 1, renderer));
		assert(wlr_screencopy_manager_v1_create(display));
		wlr_output_create_global(output, display);
		assert(wl_display_add_socket(display, "vulkan-test") == 0);
		struct wlr_buffer *buffer = new_buffer(320, 240, DRM_FORMAT_XRGB8888, !serve_cpu);
		puts("READY"); fflush(stdout);
		for (unsigned i = 0; i < 160; i++) {
			draw(renderer, buffer, textures[serve_cpu ? 1 : 0], 3, false);
			wlr_output_state_init(&state);
			wlr_output_state_set_buffer(&state, buffer);
			assert(wlr_output_commit_state(output, &state));
			wlr_output_state_finish(&state);
			wl_display_flush_clients(display);
			assert(wl_event_loop_dispatch(wl_display_get_event_loop(display), 16) >= 0);
		}
		wl_display_destroy_clients(display);
		wlr_buffer_drop(buffer);
		goto finish;
	}
	for (unsigned format = 0; format < 2; format++) {
		uint32_t fourcc = format ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_XRGB8888;
		const struct wlr_drm_format *format_info =
			wlr_drm_format_set_get(wlr_renderer_get_render_formats(gpu), fourcc);
		assert(format_info);
		struct wlr_buffer *gb = wlr_allocator_create_buffer(&allocator, 320, 240, format_info);
		assert(gb);
		struct wlr_buffer *cb = new_buffer(320, 240, fourcc, false);
		for (unsigned frame = 0; frame < 16; frame++) {
			draw(gpu, gb, textures[0], frame % 8, frame >= 8);
			draw(cpu, cb, textures[1], frame % 8, frame >= 8);
			unsigned error = compare(gpu, gb, cpu, cb);
			if (error > worst) worst = error;
			wlr_output_state_init(&state);
			wlr_output_state_set_buffer(&state, gb);
			assert(wlr_output_commit_state(output, &state));
			wlr_output_state_finish(&state);
			wl_event_loop_dispatch(wl_display_get_event_loop(display), 0);
		}
		assert(ps5_renderer_drain(gpu));
		wlr_buffer_drop(gb); wlr_buffer_drop(cb);
	}
finish:
	assert(ps5_renderer_drain(cpu));
	wlr_texture_destroy(textures[0]); wlr_texture_destroy(textures[1]);
	wlr_backend_destroy(backend);
	wlr_allocator_destroy(&allocator);
	wlr_renderer_destroy(gpu); wlr_renderer_destroy(cpu);
	wl_display_destroy(display);
	/* Borrowed-instance lifetime: renderer destruction must not destroy it. */
	count = 0;
	assert(vkEnumeratePhysicalDevices(instance, &count, NULL) == VK_SUCCESS && count == 1);
	vkDestroyInstance(instance, NULL);
	dlclose(library);
	printf("PASS: 32 headless frames, XRGB/ARGB, 8 transforms, clipping, blending, readback; max RGB error=%u/255\n", worst);
	return 0;
}
