/* E1: foreground direct-memory scanout import, no VideoOut.
 * E2: same GPU draw into three registered VideoOut images, no Wayland clients.
 * ABI sources: ps5.h; Mesa vk_internal_exts.h; plan B.3. */
#include "ps5.h"
#include "ps5log.h"
#include "tiling.h"
#include <drm_fourcc.h>
#include <wlr/render/vulkan.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/pass.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/util/log.h>
#ifndef SCANOUT_STAGE
#define SCANOUT_STAGE 1
#endif
#define WIDTH 1920u
#define HEIGHT 1080u
#define BYTES (10u * 1024u * 1024u)
struct target { struct wlr_buffer base; void *pixels; };
static void target_destroy(struct wlr_buffer *base) { wlr_buffer_finish(base); }
static bool target_host(struct wlr_buffer *base, struct wlr_host_memory_attributes *attributes) {
 struct target *target = wl_container_of(base, target, base);
 *attributes = (struct wlr_host_memory_attributes){.data = target->pixels,
  .size = BYTES, .format = DRM_FORMAT_XRGB8888, .scanout = true};
 return true;
}
static const struct wlr_buffer_impl target_impl = {.destroy = target_destroy, .get_host_memory = target_host};
static _Noreturn void finish(int code) {
 ps5log("EXIT %d", code); ps5log_flush_wait(1500);
 sceSystemServiceLoadExec("exit", NULL);
 for (;;) sleep(1);
}
static void *deadline(void *unused) {
 (void)unused; sleep(55);
 ps5log("STOP E%d deadline; preserving potentially GPU-owned mappings", SCANOUT_STAGE);
 finish(124);
}
static uint32_t pattern(unsigned x, unsigned y) {
 /* All x/y bits survive; coarse blue bits are separated by four UNORM
  * levels so a one-LSB rendering tolerance cannot hide a 256-pixel band. */
 return 0xff000000u | ((y & 255u) << 16) | ((x & 255u) << 8) |
  (((x >> 8) | ((y >> 8) << 3)) * 4);
}
static int draw(struct wlr_renderer *renderer, struct target *target) {
 uint32_t *pixels = malloc(WIDTH * HEIGHT * 4);
 if (!pixels) return 1;
 for (unsigned y = 0; y < HEIGHT; ++y) for (unsigned x = 0; x < WIDTH; ++x)
  pixels[y * WIDTH + x] = pattern(x, y);
 struct wlr_texture *texture = wlr_texture_from_pixels(renderer, DRM_FORMAT_XRGB8888,
  WIDTH * 4, WIDTH, HEIGHT, pixels);
 free(pixels); if (!texture) return 1;
 struct wlr_color_transform *linear = wlr_color_transform_init_linear_to_inverse_eotf(
  WLR_COLOR_TRANSFER_FUNCTION_EXT_LINEAR);
 if (!linear) { wlr_texture_destroy(texture); return 1; }
 struct wlr_render_pass *pass = wlr_renderer_begin_buffer_pass(renderer, &target->base,
  &(struct wlr_buffer_pass_options){.color_transform = linear});
 if (!pass) { wlr_color_transform_unref(linear); wlr_texture_destroy(texture); return 1; }
 wlr_render_pass_add_rect(pass, &(struct wlr_render_rect_options){
  .box = {0, 0, WIDTH, HEIGHT}, .color = {0, 0, 0, 1}, .blend_mode = WLR_RENDER_BLEND_MODE_NONE});
 wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
  .texture = texture, .dst_box = {0, 0, WIDTH, HEIGHT},
  .filter_mode = WLR_SCALE_FILTER_NEAREST, .blend_mode = WLR_RENDER_BLEND_MODE_NONE,
  .transfer_function = WLR_COLOR_TRANSFER_FUNCTION_EXT_LINEAR});
 bool submitted = wlr_render_pass_submit(pass);
 /* the renderer submits host-memory targets without a CPU wait: complete the render before the readback below */
 if (submitted) submitted = wlr_vk_renderer_host_wait(renderer, wlr_vk_renderer_host_submit_point(renderer), 2000000000ull);
 ps5log("E%d render submit=%d (host-memory pass completed by the caller's timeline wait)", SCANOUT_STAGE, submitted);
 if (!submitted) finish(2); /* Never tear down potentially submitted images. */
 wlr_texture_destroy(texture);
 wlr_color_transform_unref(linear);
 size_t bad = 0; unsigned maximum_delta = 0;
 for (unsigned y = 0; y < HEIGHT; ++y) for (unsigned x = 0; x < WIDTH; ++x) {
  size_t offset = (y / 128) * (128 * WIDTH) + (x / 512) * 65536 + tile_offset(x % 512, y % 128);
  uint32_t actual = ((uint32_t *)target->pixels)[offset];
  unsigned delta = 0;
  for (unsigned shift = 0; shift < 24; shift += 8) {
   int difference = (int)((actual >> shift) & 255) - (int)((pattern(x, y) >> shift) & 255);
   unsigned absolute = abs(difference);
   if (absolute > delta) delta = absolute;
  }
  if (delta > maximum_delta) maximum_delta = delta;
  if (delta > 1) {
   if (bad < 4) ps5log("mismatch x=%u y=%u actual=%08x expected=%08x", x, y, actual, pattern(x, y));
   ++bad;
  }
 }
 ps5log("E%d CPU tile readback pixels=%u mismatches=%zu maximum_channel_delta=%u tolerance=1",
  SCANOUT_STAGE, WIDTH * HEIGHT, bad, maximum_delta);
 return bad != 0;
}
static uint32_t capture_pixel(void *data, unsigned x, unsigned y) {
 struct target *target = data;
 return ((uint32_t *)target->pixels)[(y / 128) * (128 * WIDTH) + (x / 512) * 65536 + tile_offset(x % 512, y % 128)];
}
int main(void) {
 ps5log_init("ps5wl-scanout", 9649 + SCANOUT_STAGE);
 pthread_t watchdog;
 if (pthread_create(&watchdog, NULL, deadline, NULL)) finish(1);
 pthread_detach(watchdog);
 wlr_log_init(WLR_DEBUG, NULL);
 struct ps5_app_info app = {0};
 if (sceKernelGetAppInfo(getpid(), &app) || app.app_id != (uint32_t)sceSystemServiceGetAppIdOfRunningBigApp()) finish(1);
 setenv("PS5WL_RENDERER", "vulkan", 1);
 bool gpu = false;
 struct wlr_renderer *renderer = ps5_renderer_create(&gpu);
 if (!renderer || !gpu) finish(1);
 int types[] = {12, 3};
 for (unsigned type_index = 0; type_index < (SCANOUT_STAGE == 1 ? 2u : 1u); ++type_index) {
  unsigned count = SCANOUT_STAGE == 1 ? 1 : 3;
  int64_t physical = 0; void *mapping = NULL;
  int rc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), count * BYTES, 0x200000, types[type_index], &physical);
  ps5log("E%d direct type=%d allocate rc=%#x bytes=%u", SCANOUT_STAGE, types[type_index], rc, count * BYTES);
  if (rc) finish(1);
  rc = sceKernelMapDirectMemory(&mapping, count * BYTES, 0x33, 0, physical, 0x200000);
  ps5log("E%d direct map rc=%#x ptr=%p", SCANOUT_STAGE, rc, mapping);
  if (rc) finish(1);
  memset(mapping, 0xa5, count * BYTES);
  struct target targets[3] = {0};
  for (unsigned i = 0; i < count; ++i) {
   targets[i].pixels = (char *)mapping + i * BYTES;
   wlr_buffer_init(&targets[i].base, &target_impl, WIDTH, HEIGHT);
  }
  int video = -1;
  struct ps5_video_buffer buffers[3] = {0};
  struct ps5_capture *capture = NULL;
  struct wl_display *display = NULL;
  if (SCANOUT_STAGE == 2) {
   video = sceVideoOutOpen(0xff, 0, 0, NULL);
   ps5log("E2 VideoOut open=%#x", video); if (video < 0) finish(1);
   rc = sceVideoOutSetFlipRate(video, 0);
   ps5log("E2 SetFlipRate rc=%#x", rc); if (rc) finish(1);
   for (unsigned i = 0; i < count; ++i) buffers[i].data = targets[i].pixels;
   struct ps5_video_attr attributes = {0};
   sceVideoOutSetBufferAttribute2(&attributes, UINT64_C(0x8000000022000000), 0, WIDTH, HEIGHT, 0, 0, 0);
   rc = sceVideoOutRegisterBuffers2(video, 0, 0, buffers, count, &attributes, 0, NULL);
   ps5log("E2 RegisterBuffers2 rc=%#x attribute=8000000022000000", rc); if (rc) finish(1);
  }
  for (unsigned i = 0; i < count; ++i)
   if (draw(renderer, &targets[i])) finish(1);
  if (SCANOUT_STAGE == 2) {
   display = wl_display_create();
   if (!display) finish(1);
   struct wl_event_loop *loop = wl_display_get_event_loop(display);
   capture = ps5_capture_create(loop, WIDTH, HEIGHT, capture_pixel, &targets[0]);
   if (!capture) finish(1);
   struct timespec start, now; clock_gettime(CLOCK_MONOTONIC, &start);
   unsigned flips = 0;
   while (flips < 900) {
    rc = sceVideoOutSubmitFlip(video, flips % 3, 1, flips + 1);
    if (rc) { ps5log("E2 SubmitFlip rc=%#x", rc); finish(1); }
    uint64_t status[16] = {0};
    struct timespec begin; clock_gettime(CLOCK_MONOTONIC, &begin);
    do {
     wl_event_loop_dispatch(loop, 1);
     rc = sceVideoOutGetFlipStatus(video, status);
     clock_gettime(CLOCK_MONOTONIC, &now);
     if (rc || now.tv_sec - begin.tv_sec >= 2) finish(1);
    } while (status[3] != flips + 1);
    ++flips;
    if (flips % 120 == 0) {
     double elapsed = now.tv_sec - start.tv_sec + (now.tv_nsec - start.tv_nsec) / 1e9;
     ps5log("E2 flips=%u elapsed=%.3f rate=%.3fHz", flips, elapsed, flips / elapsed);
    }
   }
  }
  /* Renderer addons import these images. Destroy them before VideoOut, then
   * unmap/release only after VideoOut has relinquished all registered images. */
  for (unsigned i = 0; i < count; ++i) wlr_buffer_drop(&targets[i].base);
  if (SCANOUT_STAGE == 2) {
   wlr_renderer_destroy(renderer); renderer = NULL; ps5_renderer_finish();
   ps5_capture_destroy(capture); wl_display_destroy(display);
   ps5log("E2 close-only teardown (SDL_ps5video.c@ee4c47d)");
   rc = sceVideoOutClose(video);
   ps5log("E2 VideoOut close rc=%#x", rc); if (rc) finish(1);
  }
  rc = sceKernelMunmap(mapping, count * BYTES);
  ps5log("direct munmap rc=%#x", rc); if (rc) finish(1);
  rc = sceKernelReleaseDirectMemory(physical, count * BYTES);
  ps5log("direct release rc=%#x", rc); if (rc) finish(1);
 }
 if (renderer) { wlr_renderer_destroy(renderer); ps5_renderer_finish(); }
 ps5log("E%d RESULT PASS", SCANOUT_STAGE);
 finish(0);
}
