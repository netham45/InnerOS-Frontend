#include "zc_scanout.h"

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <drm_fourcc.h>
#include <vulkan/vulkan.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>
#include "ps5-zc-scanout-server-protocol.h"
#include "ps5.h"
#include "ps5log.h"
#include "ps5wl_gpud.h"
#include "zc_desc.h"

/* desc is precisely the SCANOUT_EXPORT words after the opaque handle.
 * Never trust it to name physical memory until gpud acquires a live ticket. */
enum {
    DESC_PHYS = 0, DESC_EXTENT = 2, DESC_ALIGNMENT = 4,
    DESC_WIDTH = 5, DESC_HEIGHT = 6, DESC_DEPTH = 7,
    DESC_MIPS = 8, DESC_LAYERS = 9, DESC_SAMPLES = 10,
    DESC_FORMAT = 11, DESC_USAGE = 12, DESC_FLAGS = 13,
    DESC_TILING = 14, DESC_MODIFIER = 15, DESC_PLANES = 17,
    DESC_PLANE0_STRIDE = 18, DESC_PLANE0_OFFSET = 19,
    DESC_IMAGE_FLAGS = 22, DESC_WORDS = 23,
};

struct ps5_zc_scanout {
    struct wl_display *display;
    struct wl_global *global;
    struct wlr_scene *scene;
    struct wlr_renderer *renderer;
    struct wlr_output *output;
    struct wl_listener new_output, output_present, output_destroy;
    struct wl_list images;
    struct ps5_zc_image *active;
    unsigned imported; /* images holding a mapped, acquired buffer (bounded) */
};

/* Live imported images the core may keep at once (its scanout export cache
 * plus the 2D window plus an eviction overlap). create_image beyond this is
 * answered failed(EAGAIN = 35) BEFORE anything is acquired or mapped: the
 * only way 35 is ever returned, and transient by construction: destroy an
 * older image, then retry the same handle. Every other failure is terminal. */
#define PS5_ZC_MAX_IMAGES 8u

/* The mapped, acquired scanout image as a wlr_buffer: the Wayland global's
 * images and the E2 console oracle share exactly this import path. */
struct ps5_zc_buffer {
    struct wlr_buffer base;
    struct wlr_host_memory_attributes host;
    struct ps5wl_gpud_scanout_ticket *ticket;
    uint64_t handle;
    bool dumb; /* host.data is gpud's window over guest RAM: gpud owns its mapping */
};

struct ps5_zc_image {
    struct ps5_zc_scanout *owner;
    struct wl_resource *resource;
    struct wlr_buffer *buffer;
    struct wlr_scene_buffer *node;
    struct wlr_texture *texture;
    struct wl_list link;
    uint64_t handle;
    uint32_t pending_seq;
    uint32_t min_commit_seq;
    bool pending, failed;
};

static uint64_t words64(const uint32_t *words) {
    return (uint64_t)words[0] | ((uint64_t)words[1] << 32);
}

static struct ps5_zc_buffer *zc_buffer_from(struct wlr_buffer *base) {
    struct ps5_zc_buffer *buffer;
    return wl_container_of(base, buffer, base);
}

static bool zc_buffer_get_host_memory(struct wlr_buffer *base,
        struct wlr_host_memory_attributes *attrs) {
    *attrs = zc_buffer_from(base)->host;
    return true;
}

static void zc_buffer_destroy(struct wlr_buffer *base) {
    struct ps5_zc_buffer *buffer = zc_buffer_from(base);
    wlr_buffer_finish(base); /* renderer addons free VkImage/VkMemory first */
    if (buffer->host.data && !buffer->dumb) {
        int rc = sceKernelMunmap(buffer->host.data, buffer->host.size);
        if (rc) {
            /* A live GPU import may still reference these physical pages.
             * Retain gpud's ticket rather than reuse an unverified mapping. */
            ps5log("zero-copy image unmap failed handle=%llu rc=%#x; retaining gpud pin",
                (unsigned long long)buffer->handle, rc);
            free(buffer);
            return;
        }
    }
    if (buffer->ticket) ps5wl_gpud_scanout_release(buffer->ticket);
    free(buffer);
}

static const struct wlr_buffer_impl zc_buffer_impl = {
    .destroy = zc_buffer_destroy,
    .get_host_memory = zc_buffer_get_host_memory,
};

struct wlr_buffer *ps5_zc_buffer_create(uint64_t handle, const uint32_t *desc,
        size_t words, uint32_t width, uint32_t height, int *error) {
    int rc = 0;
    if (!error) error = &rc;
    *error = 0;
    if (!desc || words != DESC_WORDS || !width || !height ||
            width > INT_MAX || height > INT_MAX) { *error = EINVAL; return NULL; }
    struct ps5_zc_buffer *buffer = calloc(1, sizeof(*buffer));
    if (!buffer) { *error = ENOMEM; return NULL; }
    buffer->handle = handle;
    /* The wire descriptor is an untrusted claim until gpud matches every word
     * against a live export and pins it with an independent reference. */
    rc = ps5wl_gpud_scanout_acquire(handle, desc, DESC_WORDS, &buffer->ticket);
    if (rc || !buffer->ticket) {
        *error = rc ? rc : EPROTO;
        free(buffer);
        return NULL;
    }
    if (ps5_zc_desc_is_dumb(desc)) {
        /* A dumb (2D) scanout: gpud already mapped the guest's own pixels; the
         * live ticket must name exactly that window before we sample it. The
         * ticket (held until our VkImage is gone) keeps the mapping alive. */
        size_t window_bytes = 0;
        const void *window = ps5wl_gpud_scanout_window(buffer->ticket, &window_bytes);
        unsigned dumb_bad = ps5_zc_desc_check_dumb(desc, width, height);
        if (!dumb_bad && (!window || (uintptr_t)window != (uintptr_t)words64(desc + DESC_PHYS) ||
                window_bytes != (size_t)words64(desc + DESC_EXTENT)))
            dumb_bad = 20;
        if (dumb_bad) {
            ps5log("zero-copy dumb descriptor refused handle=%llu reason=%u", (unsigned long long)handle, dumb_bad);
            *error = EINVAL;
            ps5wl_gpud_scanout_release(buffer->ticket);
            free(buffer);
            return NULL;
        }
        buffer->dumb = true;
        /* X variants and alpha variants alike are shown opaque (a scanout). */
        buffer->host = (struct wlr_host_memory_attributes){
            .data = (void *)window, .size = window_bytes,
            .format = desc[DESC_FORMAT] == VK_FORMAT_R8G8B8A8_UNORM ?
                DRM_FORMAT_XBGR8888 : DRM_FORMAT_XRGB8888,
            .sampled_image = true,
            .vk_format = desc[DESC_FORMAT], .vk_usage = desc[DESC_USAGE],
            .vk_flags = desc[DESC_FLAGS], .vk_tiling = desc[DESC_TILING],
            .depth = 1, .mip_levels = 1, .array_layers = 1, .samples = 1,
            .modifier = words64(desc + DESC_MODIFIER),
            .planes = 1, .plane0_stride = desc[DESC_PLANE0_STRIDE],
            .plane0_offset = desc[DESC_PLANE0_OFFSET],
        };
        wlr_buffer_init(&buffer->base, &zc_buffer_impl, width, height);
        return &buffer->base;
    }
    unsigned bad = ps5_zc_desc_check(desc, width, height);
    if (bad) {
        ps5log("zero-copy descriptor refused handle=%llu reason=%u", (unsigned long long)handle, bad);
        *error = EINVAL;
        ps5wl_gpud_scanout_release(buffer->ticket);
        free(buffer);
        return NULL;
    }
    uint64_t physical = words64(desc + DESC_PHYS);
    uint64_t extent = words64(desc + DESC_EXTENT);
    uint32_t alignment = desc[DESC_ALIGNMENT];
    void *mapped = NULL;
    rc = sceKernelMapDirectMemory(&mapped, (size_t)extent, 0x33, 0,
        (intptr_t)physical, alignment);
    if (rc || !mapped) {
        *error = rc ? EIO : ENOMEM;
        ps5wl_gpud_scanout_release(buffer->ticket);
        free(buffer);
        return NULL;
    }
    /* vrend keeps guest B8G8R8A8/X8 resources as GL_RGBA8, so the Zink image
     * is R8G8B8A8; wlroots' XBGR8888/XRGB8888 are the opaque (alpha ONE)
     * scanout views of the two byte orders. */
    buffer->host = (struct wlr_host_memory_attributes){
        .data = mapped, .size = (size_t)extent,
        .format = desc[DESC_FORMAT] == VK_FORMAT_R8G8B8A8_UNORM ?
            DRM_FORMAT_XBGR8888 : DRM_FORMAT_XRGB8888,
        .sampled_image = true,
        .vk_format = desc[DESC_FORMAT], .vk_usage = desc[DESC_USAGE],
        .vk_flags = desc[DESC_FLAGS], .vk_tiling = desc[DESC_TILING],
        .depth = desc[DESC_DEPTH], .mip_levels = desc[DESC_MIPS],
        .array_layers = desc[DESC_LAYERS], .samples = desc[DESC_SAMPLES],
        .modifier = words64(desc + DESC_MODIFIER),
        .planes = desc[DESC_PLANES], .plane0_stride = desc[DESC_PLANE0_STRIDE],
        .plane0_offset = desc[DESC_PLANE0_OFFSET],
    };
    wlr_buffer_init(&buffer->base, &zc_buffer_impl, width, height);
    return &buffer->base;
}

static void image_fail(struct ps5_zc_image *image, uint32_t reason) {
    if (image->failed) return;
    image->failed = true;
    image->pending = false;
    if (image->node) wlr_scene_node_set_enabled(&image->node->node, false);
    ps5log("zero-copy scanout failed handle=%llu reason=%u", (unsigned long long)image->handle, reason);
    ps5_zc_image_send_failed(image->resource, reason);
}

static void image_present(struct wl_client *client, struct wl_resource *resource,
        uint32_t seq, int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)client;
    PS5_SAFETY_MARK_CALLBACK("zc_image_present");
    struct ps5_zc_image *image = wl_resource_get_user_data(resource);
    struct ps5_zc_scanout *owner = image->owner;
    if (image->failed || !image->buffer) return;
    if (image->pending || !owner->output || width <= 0 || height <= 0 ||
            x < 0 || y < 0 || x > image->buffer->width - width ||
            y > image->buffer->height - height) {
        image_fail(image, image->pending ? EBUSY : EINVAL);
        return;
    }
    /* Another image takes the screen: the old one stays valid (the core caches
     * several and flips between them); only its scene node is hidden. A frame
     * of the old image still pending was superseded, never shown: it is
     * completed by the same commit that shows this one (output_present). */
    if (owner->active && owner->active != image && owner->active->node)
        wlr_scene_node_set_enabled(&owner->active->node->node, false);
    owner->active = image;
    pixman_region32_t damage;
    pixman_region32_init_rect(&damage, x, y, width, height);
    wlr_scene_node_set_enabled(&image->node->node, true);
    wlr_scene_buffer_set_buffer_with_damage(image->node, image->buffer, &damage);
    pixman_region32_fini(&damage);
    image->pending_seq = seq;
    image->min_commit_seq = owner->output->commit_seq + 1;
    image->pending = true;
    wlr_output_schedule_frame(owner->output);
}

static void image_destroy_request(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    PS5_SAFETY_MARK_CALLBACK("zc_image_destroy");
    wl_resource_destroy(resource);
}

static const struct ps5_zc_image_interface image_impl = {
    .present = image_present,
    .destroy = image_destroy_request,
};

static void image_destroy_resource(struct wl_resource *resource) {
    struct ps5_zc_image *image = wl_resource_get_user_data(resource);
    wl_list_remove(&image->link);
    if (image->owner->active == image) image->owner->active = NULL;
    image->resource = NULL;
    image->pending = false;
    if (image->node) {
        wlr_scene_node_destroy(&image->node->node);
        image->node = NULL;
    }
    if (image->texture) wlr_texture_destroy(image->texture);
    if (image->buffer) {
        wlr_buffer_drop(image->buffer);
        image->owner->imported--;
    }
    free(image);
}

static void create_image(struct wl_client *client, struct wl_resource *resource,
        uint32_t id, uint32_t handle_lo, uint32_t handle_hi,
        uint32_t width, uint32_t height, struct wl_array *raw) {
    PS5_SAFETY_MARK_CALLBACK("zc_image_create");
    struct ps5_zc_scanout *owner = wl_resource_get_user_data(resource);
    struct ps5_zc_image *image = calloc(1, sizeof(*image));
    if (!image) { wl_client_post_no_memory(client); return; }
    image->resource = wl_resource_create(client, &ps5_zc_image_interface, 1, id);
    if (!image->resource) { free(image); wl_client_post_no_memory(client); return; }
    image->owner = owner;
    image->handle = (uint64_t)handle_lo | ((uint64_t)handle_hi << 32);
    wl_list_insert(&owner->images, &image->link);
    wl_resource_set_implementation(image->resource, &image_impl, image, image_destroy_resource);

    if (!raw || raw->size != DESC_WORDS * sizeof(uint32_t) || !raw->data) {
        image_fail(image, EINVAL); return;
    }
    if (owner->imported >= PS5_ZC_MAX_IMAGES) {
        image_fail(image, EAGAIN);
        return;
    }
    int error = 0;
    image->buffer = ps5_zc_buffer_create(image->handle, raw->data, DESC_WORDS,
        width, height, &error);
    if (!image->buffer) { image_fail(image, error ? (uint32_t)error : EPROTO); return; }
    owner->imported++;
    image->texture = wlr_texture_from_buffer(owner->renderer, image->buffer);
    if (!image->texture) { image_fail(image, EINVAL); return; }
    image->node = wlr_scene_buffer_create(&owner->scene->tree, NULL);
    if (!image->node) { image_fail(image, ENOMEM); return; }
    wlr_scene_node_set_enabled(&image->node->node, false);
    ps5log("zero-copy image imported handle=%llu %ux%u extent=%zu",
        (unsigned long long)image->handle, width, height,
        zc_buffer_from(image->buffer)->host.size);
}

static const struct ps5_zc_scanout_interface scanout_impl = {
    .create_image = create_image,
};

static void bind_scanout(struct wl_client *client, void *data,
        uint32_t version, uint32_t id) {
    PS5_SAFETY_MARK_CALLBACK("zc_scanout_bind");
    struct wl_resource *resource = wl_resource_create(client,
        &ps5_zc_scanout_interface, version, id);
    if (!resource) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(resource, &scanout_impl, data, NULL);
}

static void output_present(struct wl_listener *listener, void *event_data) {
    PS5_SAFETY_MARK_CALLBACK("zc_output_present");
    struct ps5_zc_scanout *owner = wl_container_of(listener, owner, output_present);
    const struct wlr_output_event_present *event = event_data;
    if (!event->presented || event->output != owner->output) return;
    struct ps5_zc_image *image;
    wl_list_for_each(image, &owner->images, link) {
        if (image->pending &&
                (int32_t)(event->commit_seq - image->min_commit_seq) >= 0) {
            image->pending = false;
            ps5_zc_image_send_done(image->resource, image->pending_seq);
        }
    }
}

static void output_destroy(struct wl_listener *listener, void *event_data) {
    PS5_SAFETY_MARK_CALLBACK("zc_output_destroy");
    (void)event_data;
    struct ps5_zc_scanout *owner = wl_container_of(listener, owner, output_destroy);
    wl_list_remove(&owner->output_present.link);
    wl_list_remove(&owner->output_destroy.link);
    wl_list_init(&owner->output_present.link);
    wl_list_init(&owner->output_destroy.link);
    owner->output = NULL;
    struct ps5_zc_image *image;
    wl_list_for_each(image, &owner->images, link) image_fail(image, ENODEV);
}

static void new_output(struct wl_listener *listener, void *data) {
    PS5_SAFETY_MARK_CALLBACK("zc_new_output");
    struct ps5_zc_scanout *owner = wl_container_of(listener, owner, new_output);
    if (owner->output) return; /* PS5 VideoOut has exactly one output. */
    owner->output = data;
    wl_signal_add(&owner->output->events.present, &owner->output_present);
    wl_signal_add(&owner->output->events.destroy, &owner->output_destroy);
}

struct ps5_zc_scanout *ps5_zc_scanout_create(struct wl_display *display,
        struct wlr_backend *backend, struct wlr_renderer *renderer,
        struct wlr_scene *scene) {
    struct ps5_zc_scanout *owner = calloc(1, sizeof(*owner));
    if (!owner) return NULL;
    owner->display = display;
    owner->scene = scene;
    owner->renderer = renderer;
    wl_list_init(&owner->images);
    wl_list_init(&owner->output_present.link);
    wl_list_init(&owner->output_destroy.link);
    owner->new_output.notify = new_output;
    owner->output_present.notify = output_present;
    owner->output_destroy.notify = output_destroy;
    wl_signal_add(&backend->events.new_output, &owner->new_output);
    owner->global = wl_global_create(display, &ps5_zc_scanout_interface, 1,
        owner, bind_scanout);
    if (!owner->global) {
        wl_list_remove(&owner->new_output.link);
        free(owner);
        return NULL;
    }
    return owner;
}

void ps5_zc_scanout_destroy(struct ps5_zc_scanout *owner) {
    if (!owner) return;
    while (!wl_list_empty(&owner->images)) {
        struct ps5_zc_image *image = wl_container_of(owner->images.next, image, link);
        wl_resource_destroy(image->resource);
    }
    if (owner->output) {
        wl_list_remove(&owner->output_present.link);
        wl_list_remove(&owner->output_destroy.link);
    }
    wl_list_remove(&owner->new_output.link);
    wl_global_destroy(owner->global);
    free(owner);
}
