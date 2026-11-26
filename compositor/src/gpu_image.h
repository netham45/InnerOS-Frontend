/* The scanout images the GPU host (gpu_host.c) has handed the core, and the compositor's claim on them.
 *
 * The core asks the host for an IMAGE of the memory behind a scanout (struct lkl_gpu_image, lkl_gpu_host_ops.scanout_image): a window of this process, mapped for the GPU, plus a descriptor of the
 * LKL_GPU_IMAGE_WORDS words zc_desc.h names.  The core forwards the descriptor over the compositor's ps5_zc_scanout global; the compositor MUST NOT sample an address the wire names unless it is
 * exactly a window the host made and still holds: ps5wl_gpu_image_acquire() answers that and pins the window.  The window is unmapped only when BOTH the core released the image
 * (lkl_gpu_host_ops.image_release) and every acquire was put: a VkImage the compositor still reads never loses its memory, and the core never waits for the compositor's renderer.
 * Pure (no virglrenderer, no SDK): shared by gpu_host.c, zc_scanout.c and the host test. */
#ifndef PS5WL_GPU_IMAGE_H
#define PS5WL_GPU_IMAGE_H

#include <stddef.h>
#include <stdint.h>

#define PS5WL_GPU_IMAGE_WORDS 23u

typedef void (*ps5wl_gpu_image_free_fn)(void *priv);

/* The host: a new image whose descriptor is desc.  Returns the handle (nonzero, never reused) holding the core's reference, or 0 when out of memory.  free_fn(priv) runs, once, on whichever thread drops the last reference. */
uint64_t ps5wl_gpu_image_add(const uint32_t desc[PS5WL_GPU_IMAGE_WORDS], ps5wl_gpu_image_free_fn free_fn, void *priv);
/* The core's reference goes (lkl_gpu_host_ops.image_release).  An unknown handle is refused (-1): never a double free. */
int ps5wl_gpu_image_release(uint64_t handle);
/* The compositor: pin the live image `handle` iff its descriptor is exactly desc[0..words).  Returns a token for ps5wl_gpu_image_put, or NULL (unknown / released / another descriptor). */
void *ps5wl_gpu_image_acquire(uint64_t handle, const uint32_t *desc, size_t words);
void ps5wl_gpu_image_put(void *token);
/* Images still held by anyone. */
unsigned ps5wl_gpu_image_live(void);
/* HALT: wait up to timeout_ms for every image to go; returns how many are still held (their windows stay mapped: the caller must not return the memory behind them). */
unsigned ps5wl_gpu_image_wait_idle(unsigned timeout_ms);

#endif
