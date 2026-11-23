#ifndef PS5WL_ZC_SCANOUT_H
#define PS5WL_ZC_SCANOUT_H

#include <stddef.h>
#include <stdint.h>

struct wl_display;
struct wlr_backend;
struct wlr_renderer;
struct wlr_scene;
struct ps5_zc_scanout;
struct wlr_buffer;

/* PS5 session only: never falls back to a CPU readback or wl_shm upload. */
struct ps5_zc_scanout *ps5_zc_scanout_create(struct wl_display *display,
    struct wlr_backend *backend, struct wlr_renderer *renderer,
    struct wlr_scene *scene);
/* gpud-validated direct-memory image as a host-memory wlr_buffer (sampled
 * texture source). Shared by the Wayland global and the E2 console oracle.
 * Returns NULL and a positive errno in *error; destroy unmaps and releases
 * the gpud ticket after the renderer addons are gone. */
struct wlr_buffer *ps5_zc_buffer_create(uint64_t handle, const uint32_t *desc,
    size_t words, uint32_t width, uint32_t height, int *error);
void ps5_zc_scanout_destroy(struct ps5_zc_scanout *owner);
#if defined(PS5WL_ZC_TRACE) && PS5WL_ZC_TRACE
void ps5_zc_scanout_trace_report(struct ps5_zc_scanout *owner); /* host tests */
#endif

#endif
