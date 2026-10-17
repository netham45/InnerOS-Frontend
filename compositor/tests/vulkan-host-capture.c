#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "wlr-screencopy-unstable-v1-client-protocol.h"

struct capture {
	struct wl_display *display;
	struct wl_shm *shm;
	struct wl_output *output;
	struct zwlr_screencopy_manager_v1 *manager;
	struct wl_buffer *buffer;
	uint32_t width, height, stride;
	void *pixels;
	size_t size;
	bool done;
};
static void global(void *data, struct wl_registry *registry, uint32_t id, const char *name, uint32_t version) {
	struct capture *capture = data;
	(void)version;
	if (!strcmp(name, "wl_shm")) capture->shm = wl_registry_bind(registry, id, &wl_shm_interface, 1);
	if (!strcmp(name, "wl_output")) capture->output = wl_registry_bind(registry, id, &wl_output_interface, 1);
	if (!strcmp(name, "zwlr_screencopy_manager_v1")) capture->manager = wl_registry_bind(registry, id, &zwlr_screencopy_manager_v1_interface, 1);
}
static void removed(void *data, struct wl_registry *registry, uint32_t id) { (void)data; (void)registry; (void)id; }
static const struct wl_registry_listener registry_listener = { global, removed };
static void buffer(void *data, struct zwlr_screencopy_frame_v1 *frame,
		uint32_t format, uint32_t width, uint32_t height, uint32_t stride) {
	struct capture *capture = data;
	assert(format == WL_SHM_FORMAT_XRGB8888 || format == WL_SHM_FORMAT_ARGB8888);
	capture->width = width; capture->height = height; capture->stride = stride;
	capture->size = (size_t)height * stride;
	char path[] = "/tmp/ps5wl-vulkan-capture-XXXXXX";
	int fd = mkstemp(path);
	assert(fd >= 0 && unlink(path) == 0 && ftruncate(fd, capture->size) == 0);
	capture->pixels = mmap(NULL, capture->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	assert(capture->pixels != MAP_FAILED);
	struct wl_shm_pool *pool = wl_shm_create_pool(capture->shm, fd, capture->size);
	capture->buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride, format);
	wl_shm_pool_destroy(pool); close(fd);
	zwlr_screencopy_frame_v1_copy(frame, capture->buffer);
}
static void flags(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t value) { (void)data; (void)frame; assert(value == 0); }
static void ready(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t high, uint32_t low, uint32_t ns) {
	(void)frame; (void)high; (void)low; (void)ns; ((struct capture *)data)->done = true;
}
static void failed(void *data, struct zwlr_screencopy_frame_v1 *frame) { (void)data; (void)frame; abort(); }
static const struct zwlr_screencopy_frame_v1_listener listener = { .buffer = buffer, .flags = flags, .ready = ready, .failed = failed };
int main(int argc, char **argv) {
	assert(argc == 2);
	alarm(10);
	struct capture capture = { .display = wl_display_connect(NULL) };
	assert(capture.display);
	struct wl_registry *registry = wl_display_get_registry(capture.display);
	wl_registry_add_listener(registry, &registry_listener, &capture);
	assert(wl_display_roundtrip(capture.display) >= 0);
	assert(capture.shm && capture.output && capture.manager);
	struct zwlr_screencopy_frame_v1 *frame = zwlr_screencopy_manager_v1_capture_output(capture.manager, 0, capture.output);
	zwlr_screencopy_frame_v1_add_listener(frame, &listener, &capture);
	while (!capture.done) assert(wl_display_dispatch(capture.display) >= 0);
	FILE *file = fopen(argv[1], "wb"); assert(file);
	fprintf(file, "P6\n%u %u\n255\n", capture.width, capture.height);
	for (unsigned y = 0; y < capture.height; y++) for (unsigned x = 0; x < capture.width; x++) {
		const uint8_t *p = (const uint8_t *)capture.pixels + y * capture.stride + x * 4;
		uint8_t rgb[] = { p[2], p[1], p[0] };
		assert(fwrite(rgb, 1, 3, file) == 3);
	}
	assert(fclose(file) == 0);
	zwlr_screencopy_frame_v1_destroy(frame); wl_buffer_destroy(capture.buffer);
	munmap(capture.pixels, capture.size);
	zwlr_screencopy_manager_v1_destroy(capture.manager);
	wl_output_destroy(capture.output); wl_shm_destroy(capture.shm); wl_registry_destroy(registry);
	wl_display_flush(capture.display); wl_display_disconnect(capture.display);
	return 0;
}
