/* Exercise the real socket capture path with a deterministic RGB image, live (default) and in snapshot mode (argument "snapshot": the serving thread copies
 * the image once and a different thread encodes the copy, which this checks). */
#include "ps5.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
static atomic_uint samples;
static pthread_t main_thread;
static atomic_bool encoded_on_main;   /* set when a step ran on the wrong thread (named for the encode, the one that matters) */
static uint32_t value(unsigned x, unsigned y) {
 return 0xff000000u | ((x * 11u) << 16) | ((y * 23u) << 8) | (x ^ y);
}
static uint32_t pixel(void *data, unsigned x, unsigned y) {
 (void)data; atomic_fetch_add(&samples, 1);
 return value(x, y);
}
static void snap(void *data, void *dst) {
 (void)data;
 if (!pthread_equal(pthread_self(), main_thread)) atomic_store(&encoded_on_main, true);   /* the copy is the serving thread's */
 uint32_t *out = dst;
 for (unsigned y = 0; y < 9; ++y) for (unsigned x = 0; x < 17; ++x) out[y * 17 + x] = value(x, y);
}
static uint32_t snap_pixel(const void *snapshot, void *data, unsigned x, unsigned y) {
 (void)data; atomic_fetch_add(&samples, 1);
 if (pthread_equal(pthread_self(), main_thread)) atomic_store(&encoded_on_main, true);    /* the encode must not run on the serving thread */
 return ((const uint32_t *)snapshot)[y * 17 + x];
}
static int serve(int fd, uint32_t mask, void *data) { (void)fd; (void)mask; return !ps5_capture_serve(data); }
int main(int argc, char **argv) {
 main_thread = pthread_self();
 struct wl_display *display = wl_display_create();
 if (!display) return 1;
 struct wl_event_loop *loop = wl_display_get_event_loop(display);
 const int snapshot = argc > 1 && !strcmp(argv[1], "snapshot");
 struct ps5_capture *capture = snapshot ? ps5_capture_listen_snapshot(17, 9, 17 * 9 * 4, snap, snap_pixel, NULL) :
  ps5_capture_create(loop, 17, 9, pixel, NULL);
 if (!capture) { wl_display_destroy(display); return 2; }
 if (snapshot) wl_event_loop_add_fd(loop, ps5_capture_fd(capture), WL_EVENT_READABLE, serve, capture);
 puts("READY"); fflush(stdout);
 int rc = 0;
 while (atomic_load(&samples) < 17 * 9) if (wl_event_loop_dispatch(loop, snapshot ? 50 : -1) < 0) { rc = 3; break; }
 if (atomic_load(&encoded_on_main)) rc = 4;
 if (!ps5_capture_serve(capture)) rc = 5;                    /* nobody connects: the socket goes on listening */
 shutdown(ps5_capture_fd(capture), SHUT_RDWR);               /* what the PS5 does to it when its network goes away */
 if (ps5_capture_serve(capture)) rc = 6;
 ps5_capture_destroy(capture); wl_display_destroy(display);
 return rc;
}
