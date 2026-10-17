/* Exercise the real compositor/scene with the no-DRM host-memory renderer.
 * Renderer/allocator construction and fullscreen configure size are adapted;
 * client protocol, scene commits and output frame callbacks are production. */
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
#include <dlfcn.h>
#include <vulkan/vulkan.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/vulkan.h>
#include <ps5wl_vulkan.h>
#include <wlr/backend/headless.h>

static VkInstance instance;
static PFN_vkGetInstanceProcAddr icd_proc;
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
 wlr_buffer_finish(base);
 free(buffer->host.data); free(buffer);
}
static bool buffer_host(struct wlr_buffer *base, struct wlr_host_memory_attributes *host) {
 struct test_buffer *buffer = wl_container_of(base, buffer, base);
 *host = buffer->host; return true;
}
static const struct wlr_buffer_impl buffer_impl = {
 .destroy = buffer_destroy, .get_host_memory = buffer_host,
};
static struct wlr_buffer *allocate(struct wlr_allocator *allocator, int width,
 int height, const struct wlr_drm_format *format) {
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
struct wlr_allocator *test_allocator_create(struct wlr_backend *backend,
 struct wlr_renderer *renderer) {
 (void)backend; (void)renderer;
 struct wlr_allocator *allocator = calloc(1, sizeof(*allocator));
 assert(allocator);
 wlr_allocator_init(allocator, &allocator_impl, WLR_BUFFER_CAP_HOST_MEMORY);
 return allocator;
}
struct wlr_renderer *test_renderer_create(struct wlr_backend *backend) {
 (void)backend;
 VkPhysicalDevice physical; uint32_t count = 1;
 assert(vkEnumeratePhysicalDevices(instance, &count, &physical) == VK_SUCCESS && count == 1);
 return wlr_vk_renderer_create_with_instance(instance, physical);
}
static uint32_t fullscreen_size(struct wlr_xdg_toplevel *toplevel, int32_t width, int32_t height) {
 (void)width; (void)height;
 return wlr_xdg_toplevel_set_size(toplevel, 1280, 720);
}
static void idle_flip_contract(void) {
 struct wl_display *display = wl_display_create();
 struct wl_event_loop *loop = wl_display_get_event_loop(display);
 struct wlr_backend *backend = wlr_headless_backend_create(loop);
 struct wlr_output *output = wlr_headless_add_output(backend, 1280, 720);
 /* The PS5 backend previously left frame_pending false during idle reflip.
  * Real wlroots then accepts a client-triggered idle render too early. */
 output->frame_pending = false;
 wlr_output_schedule_frame(output);
 assert(output->idle_frame != NULL);
 puts("REPRO idle flip: unmarked pending hardware allows a scheduled frame");
 wl_event_loop_dispatch_idle(loop);
 output->frame_pending = true;
 wlr_output_schedule_frame(output);
 assert(output->idle_frame == NULL);
 wlr_output_send_frame(output);
 assert(!output->frame_pending);
 wlr_output_schedule_frame(output);
 assert(output->idle_frame != NULL);
 wl_event_loop_dispatch_idle(loop);
 wlr_backend_destroy(backend); wl_display_destroy(display);
 puts("PASS idle flip: frame_pending defers client rendering until completion");
}
int main(int argc, char **argv) {
 idle_flip_contract();
 assert(getenv("PS5WL_NO_EXTERNAL_FD") && strcmp(getenv("PS5WL_NO_EXTERNAL_FD"), "true") == 0);
 void *library = dlopen(getenv("PS5WL_VULKAN_LIBRARY"), RTLD_NOW | RTLD_LOCAL);
 assert(library);
 icd_proc = (PFN_vkGetInstanceProcAddr)dlsym(library, "vk_icdGetInstanceProcAddr");
 assert(icd_proc);
 VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
 VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
 assert(vkCreateInstance(&info, NULL, &instance) == VK_SUCCESS);
 int result = compositor_main(argc, argv);
 vkDestroyInstance(instance, NULL);
 return result;
}
