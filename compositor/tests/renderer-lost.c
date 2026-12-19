/* Host test of the compositor's renderer-loss recovery: the real compositor (ps5wl.c, scene, xdg-shell, frame callbacks, screencopy) on the headless backend with the host-memory Vulkan
 * renderer over lavapipe. Only the renderer and allocator constructors are the test's (no DRM device on the host, as vulkan-compositor.c does); every call of them makes a NEW VkDevice
 * on the one VkInstance, which is what ps5_renderer_create does after a loss on the console.
 *
 * renderer-lost-vk.c (LD_PRELOAD) makes the first device answer VK_ERROR_DEVICE_LOST after N submissions and leaves the next devices alone; renderer-lost.py runs this, a client and a capture. */
#include <wlr/backend.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_xdg_shell.h>
struct wlr_renderer *test_renderer_create(struct wlr_backend *);
struct wlr_allocator *test_allocator_create(struct wlr_backend *, struct wlr_renderer *);
static uint32_t fullscreen_size(struct wlr_xdg_toplevel *, int32_t, int32_t);
#define wlr_xdg_toplevel_set_size fullscreen_size
#define main embedded_main
#define wlr_renderer_autocreate test_renderer_create
#define wlr_allocator_autocreate test_allocator_create
#include "../src/ps5wl.c"
#undef main
#undef wlr_renderer_autocreate
#undef wlr_allocator_autocreate
#undef wlr_xdg_toplevel_set_size
#include <assert.h>
#include <vulkan/vulkan.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/vulkan.h>

static VkInstance instance;
static unsigned renderers_made;

struct test_buffer {
	struct wlr_buffer base;
	struct wlr_host_memory_attributes host;
};
static void buffer_destroy(struct wlr_buffer *base) {
	struct test_buffer *buffer = wl_container_of(base, buffer, base);
	wlr_buffer_finish(base);
	free(buffer->host.data);
	free(buffer);
}
static bool buffer_host(struct wlr_buffer *base, struct wlr_host_memory_attributes *host) {
	struct test_buffer *buffer = wl_container_of(base, buffer, base);
	*host = buffer->host;
	return true;
}
static const struct wlr_buffer_impl buffer_impl = {
	.destroy = buffer_destroy, .get_host_memory = buffer_host,
};
static struct wlr_buffer *allocate(struct wlr_allocator *allocator, int width, int height, const struct wlr_drm_format *format) {
	(void)allocator;
	struct test_buffer *buffer = calloc(1, sizeof(*buffer));
	assert(buffer);
	buffer->host.size = ((size_t)width * height * 8 + 1048576 + 16383) & ~(size_t)16383;
	assert(posix_memalign(&buffer->host.data, 16384, buffer->host.size) == 0);
	memset(buffer->host.data, 0xa5, buffer->host.size);
	buffer->host.format = format->format;
	wlr_buffer_init(&buffer->base, &buffer_impl, width, height);
	return &buffer->base;
}
static void destroy_allocator(struct wlr_allocator *allocator) { free(allocator); }
static const struct wlr_allocator_interface allocator_impl = {
	.create_buffer = allocate, .destroy = destroy_allocator,
};
struct wlr_allocator *test_allocator_create(struct wlr_backend *backend, struct wlr_renderer *renderer) {
	(void)backend; (void)renderer;
	struct wlr_allocator *allocator = calloc(1, sizeof(*allocator));
	assert(allocator);
	wlr_allocator_init(allocator, &allocator_impl, WLR_BUFFER_CAP_HOST_MEMORY);
	return allocator;
}
struct wlr_renderer *test_renderer_create(struct wlr_backend *backend) {
	(void)backend;
	if (instance == VK_NULL_HANDLE) {
		VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
		VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
		if (vkCreateInstance(&info, NULL, &instance) != VK_SUCCESS)
			return NULL;
	}
	VkPhysicalDevice physical; uint32_t count = 1;
	VkResult result = vkEnumeratePhysicalDevices(instance, &count, &physical);
	if ((result != VK_SUCCESS && result != VK_INCOMPLETE) || count != 1)
		return NULL;
	struct wlr_renderer *renderer = wlr_vk_renderer_create_with_instance(instance, physical);
	if (renderer)
		fprintf(stderr, "renderer-lost: renderer #%u made\n", ++renderers_made);
	return renderer;
}
static uint32_t fullscreen_size(struct wlr_xdg_toplevel *toplevel, int32_t width, int32_t height) {
	(void)width; (void)height;
	return wlr_xdg_toplevel_set_size(toplevel, 1280, 720);
}
int main(int argc, char **argv) {
	int result = compositor_main(argc, argv);
	fprintf(stderr, "renderer-lost: compositor ended status=%d renderers_made=%u\n", result, renderers_made);
	return result;
}
