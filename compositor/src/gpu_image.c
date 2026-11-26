#include "gpu_image.h"

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct image {
    struct image *next;
    uint64_t handle;
    uint32_t desc[PS5WL_GPU_IMAGE_WORDS];
    ps5wl_gpu_image_free_fn free_fn;
    void *priv;
    unsigned refs;          /* the core's reference (until released) + one per acquire */
    bool core_released;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t idle = PTHREAD_COND_INITIALIZER;
static struct image *images;
static uint64_t next_handle = 1;

/* lock held; the image has no reference left: unlink it and return it for the caller to free outside the lock. */
static struct image *unlink_image(struct image *image)
{
    struct image **pp = &images;
    while (*pp && *pp != image) pp = &(*pp)->next;
    if (*pp) *pp = image->next;
    return image;
}

static void finish(struct image *image)
{
    if (image->free_fn) image->free_fn(image->priv);
    free(image);
}

uint64_t ps5wl_gpu_image_add(const uint32_t desc[PS5WL_GPU_IMAGE_WORDS], ps5wl_gpu_image_free_fn free_fn, void *priv)
{
    struct image *image = calloc(1, sizeof(*image));
    if (!image) return 0;
    memcpy(image->desc, desc, sizeof(image->desc));
    image->free_fn = free_fn;
    image->priv = priv;
    image->refs = 1;
    pthread_mutex_lock(&lock);
    image->handle = next_handle++;
    image->next = images;
    images = image;
    pthread_mutex_unlock(&lock);
    return image->handle;
}

static struct image *find(uint64_t handle)
{
    struct image *image = images;
    while (image && image->handle != handle) image = image->next;
    return image;
}

/* lock held: drop one reference; the last one returns the image to free. */
static struct image *drop(struct image *image)
{
    if (--image->refs) return NULL;
    unlink_image(image);
    if (!images) pthread_cond_broadcast(&idle);
    return image;
}

int ps5wl_gpu_image_release(uint64_t handle)
{
    pthread_mutex_lock(&lock);
    struct image *image = handle ? find(handle) : NULL;
    if (!image || image->core_released) {
        pthread_mutex_unlock(&lock);
        return -1;
    }
    image->core_released = true;
    struct image *dead = drop(image);
    pthread_mutex_unlock(&lock);
    if (dead) finish(dead);
    return 0;
}

void *ps5wl_gpu_image_acquire(uint64_t handle, const uint32_t *desc, size_t words)
{
    if (!handle || !desc || words != PS5WL_GPU_IMAGE_WORDS) return NULL;
    pthread_mutex_lock(&lock);
    struct image *image = find(handle);
    if (image && (image->core_released || memcmp(image->desc, desc, sizeof(image->desc)) != 0)) image = NULL;
    if (image) image->refs++;
    pthread_mutex_unlock(&lock);
    return image;
}

void ps5wl_gpu_image_put(void *token)
{
    struct image *image = token;
    if (!image) return;
    pthread_mutex_lock(&lock);
    struct image *dead = drop(image);
    pthread_mutex_unlock(&lock);
    if (dead) finish(dead);
}

unsigned ps5wl_gpu_image_live(void)
{
    unsigned n = 0;
    pthread_mutex_lock(&lock);
    for (struct image *image = images; image; image = image->next) n++;
    pthread_mutex_unlock(&lock);
    return n;
}

unsigned ps5wl_gpu_image_wait_idle(unsigned timeout_ms)
{
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += timeout_ms / 1000;
    until.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&lock);
    while (images && pthread_cond_timedwait(&idle, &lock, &until) != ETIMEDOUT) {}
    unsigned n = 0;
    for (struct image *image = images; image; image = image->next) n++;
    pthread_mutex_unlock(&lock);
    return n;
}
