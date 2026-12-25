#ifndef PS5WL_ZC_SCANOUT_H
#define PS5WL_ZC_SCANOUT_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

struct wl_display;
struct wlr_backend;
struct wlr_renderer;
struct wlr_scene;
struct wlr_scene_tree;
struct wlr_surface_state;
struct ps5_zc_scanout;
struct wlr_buffer;
struct ps5_scanout_image;

/* Direct scanout (direct_scanout.h). False: not a zero-copy guest image; else its VideoOut-relevant description. */
bool ps5_zc_buffer_scanout(struct wlr_buffer *buffer, struct ps5_scanout_image *out);
/* The backend's answer for scanning this image out in the commit `commit_seq` (a ps5_scanout_path): the path log names it if that commit composited the image. */
void ps5_zc_buffer_scanout_result(struct wlr_buffer *buffer, uint32_t commit_seq, unsigned path);

/* PS5 session only: never falls back to a CPU readback or wl_shm upload. */
void ps5_zc_fit(int bw, int bh, int ow, int oh, int *x, int *y, int *w, int *h); /* guest image -> output rect: scaled to fill, aspect kept */
struct ps5_zc_scanout *ps5_zc_scanout_create(struct wl_display *display,
    struct wlr_backend *backend, struct wlr_renderer *renderer,
    struct wlr_scene *scene);
/* gpud-validated direct-memory or pinned host-SHM image as a sampled
 * host-memory wlr_buffer. No CPU pixel upload. Returns NULL and a positive
 * errno in *error; destroy releases the gpud ticket only after the renderer
 * addons are gone. */
struct wlr_buffer *ps5_zc_buffer_create(uint64_t handle, const uint32_t *desc,
    size_t words, uint32_t width, uint32_t height, int *error);
void ps5_zc_scanout_destroy(struct ps5_zc_scanout *owner);
/* Nothing is shown any more, for good: every image fails, now and later. The core waits for each present's answer without a deadline, and the guest with it. */
void ps5_zc_scanout_off(struct ps5_zc_scanout *owner);
/* Choose the guest's wl_shm plane only on a real buffer attachment. Zero-copy
 * presents also issue a bare wl_surface.commit, which must not select SHM. */
void ps5_zc_scanout_guest_commit(struct ps5_zc_scanout *owner,
    struct wlr_scene_tree *guest_scene, const struct wlr_surface_state *state);
/* FL1: "zc live/created/destroyed/fail/graveyard=a/b/c/d/e unmap_fail=n": images holding a gpud ticket and mapping (live), imports and releases since
 * start, refused or failed images, destroyed images parked until an in-flight render completes, and physical unmaps that failed (leaked pin).
 * Relaxed counters, any thread. Returns snprintf's length. */
int ps5_zc_scanout_line(char *buf, size_t n);
/* The render of the commit `commit_seq` completed (the backend submitted its flip): answer `done` for the frames it composed
 * and release images destroyed while it was in flight. Must follow every output commit that carried a buffer exactly once. */
void ps5_zc_scanout_render_complete(struct ps5_zc_scanout *owner, uint32_t commit_seq);
/* The renderer was replaced after a device loss: every live image's import texture is made again by the new renderer. keep_old: the lost renderer's texture is not destroyed (the console: its
 * device may still read the image and the renderer is kept for the life of the process; the texture keeps the image's buffer, so its gpud ticket stays until then). Without it the old texture
 * is destroyed (the old renderer must still be alive: destroy it afterwards). An image the new renderer cannot import is failed like any other (the guest's present is answered with failed). */
void ps5_zc_scanout_set_renderer(struct ps5_zc_scanout *owner, struct wlr_renderer *renderer, bool keep_old);
/* Frame watchdog: report (once each, with the stage and what it waits on) every present unanswered for `limit_ns`; returns how many. Runs from the owner's 50 ms timer. */
unsigned ps5_zc_scanout_stall_report(struct ps5_zc_scanout *owner, uint64_t now_ns, uint64_t limit_ns);
#if defined(PS5WL_ZC_TRACE) && PS5WL_ZC_TRACE
void ps5_zc_scanout_trace_report(struct ps5_zc_scanout *owner); /* host tests */
#endif

#endif
