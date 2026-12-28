#include "zc_scanout.h"

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <drm_fourcc.h>
#include <vulkan/vulkan.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>
#include "ps5-zc-scanout-server-protocol.h"
#include "ps5.h"
#include "ps5log.h"
#include "ps5wl_gpud.h"
#include "zc_desc.h"
#include "display_pipe.h"
#include "import_service.h"
#include "guest_clock.h"
#include "direct_scanout.h"
#include "video_mode.h"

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

/* Default-off presentation trace (PS5WL_ZC_TRACE=1, meson -Dzc_trace=true): a ring of the last events of the
 * image protocol (create / present / done / supersede / switch / destroy / drop / fail with handle, seq, commit
 * sequence) and per-interval counters, printed every 15 s on the main loop. No per-event logging: a flicker
 * or a stale frame leaves the exact present/done order in one line per interval. */
#ifndef PS5WL_ZC_TRACE
#define PS5WL_ZC_TRACE 0
#endif
#if PS5WL_ZC_TRACE
#include <time.h>
#define ZC_TRACE_RING 48u
enum { ZT_CREATE = 'C', ZT_PRESENT = 'P', ZT_DONE = 'D', ZT_SUPERSEDED = 'S', ZT_SWITCH = 'W', ZT_DESTROY = 'X', ZT_FAIL = 'F', ZT_DROP = 'R' };
struct zc_trace_event { uint32_t ms; char kind; uint32_t handle, seq, commit, arg; };
struct zc_trace {
    struct zc_trace_event ring[ZC_TRACE_RING];
    unsigned head, count;
    unsigned creates, presents, dones, superseded, switches, destroys, fails, dropped_pending, max_imported, ebusy;
    struct wl_event_source *timer;
};
static uint32_t zc_trace_ms(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)(t.tv_sec * 1000u + t.tv_nsec / 1000000u);
}
#endif

/* A scanout image destroyed while a render that may sample it is still executing: its texture and buffer are released when
 * that render completes (the host-memory render is no longer waited for at submit). */
struct zc_grave { struct zc_grave *next; struct wlr_texture *texture; struct wlr_buffer *buffer; };
/* FL1 ledger, one scanout owner per process: relaxed counters behind ps5_zc_scanout_line. */
static atomic_uint_fast64_t zc_created, zc_destroyed, zc_failed, zc_unmap_failed;
static atomic_uint zc_graveyard;
/* The import service (import_service.h): gpud's scanout lock, the direct-memory map and unmap run there, never on the wlroots thread. NULL: inline. */
static struct ps5_import_svc *zc_release_svc;
/* Frames of a guest image (or wl_shm guest frames) by the path they took: scanned out directly, or composited and why. */
static atomic_uint_fast64_t zc_paths[PS5_PATH_COUNT];
int ps5_zc_scanout_line(char *buf, size_t n) {
    const uint64_t created = atomic_load_explicit(&zc_created, memory_order_relaxed);
    const uint64_t destroyed = atomic_load_explicit(&zc_destroyed, memory_order_relaxed);
    int at = snprintf(buf, n, "zc live/created/destroyed/fail/graveyard=%llu/%llu/%llu/%llu/%u unmap_fail=%llu frames",
        (unsigned long long)(created > destroyed ? created - destroyed : 0), (unsigned long long)created,
        (unsigned long long)destroyed, (unsigned long long)atomic_load_explicit(&zc_failed, memory_order_relaxed),
        atomic_load_explicit(&zc_graveyard, memory_order_relaxed),
        (unsigned long long)atomic_load_explicit(&zc_unmap_failed, memory_order_relaxed));
    for (unsigned i = 0; i < PS5_PATH_COUNT && at >= 0 && (size_t)at < n; i++) {
        const uint64_t frames = atomic_load_explicit(&zc_paths[i], memory_order_relaxed);
        if (frames)
            at += snprintf(buf + at, n - (size_t)at, " %s=%llu", ps5_scanout_path_name((enum ps5_scanout_path)i),
                (unsigned long long)frames);
    }
    return at;
}
struct zc_clock_client {
    struct wl_list link;
    struct wl_resource *resource;
    struct ps5_zc_scanout *owner;
};

static uint64_t zc_now_ns(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}


struct ps5_zc_scanout {
    struct wl_display *display;
    struct wlr_backend *backend;
    struct wl_list clock_clients;
    struct wl_global *global;
    struct wlr_scene *scene;
    struct wlr_renderer *renderer;
    struct wlr_output *output;
    struct wl_listener new_output, output_commit, output_destroy;
    struct wlr_scene_tree *guest_scene;
    struct wl_listener guest_scene_destroy;
    struct wl_list images;
    struct ps5_zc_image *active;
    unsigned imported; /* images holding a mapped, acquired buffer (bounded) */
    unsigned importing; /* imports in flight on the import service (images whose buffer has not arrived) */
    struct ps5_import_svc *svc;
    struct wl_event_source *svc_source;
    bool render_inflight;     /* a commit was made whose render has not been reported complete (ps5_zc_scanout_render_complete) */
    bool direct_on_screen;    /* the last commit scanned a guest image out: the display reads it until the next commit's flip */
    uint64_t last_frame;      /* handle of the image the last answered or composed frame was in */
    struct zc_grave *graveyard;
    struct wl_event_source *stall_timer;
    struct ps5_path_log paths;
#if PS5WL_ZC_TRACE
    struct zc_trace trace;
#endif
};

/* The core retains up to 32 scanout images; allow two more while destroyed
 * images remain in the in-flight render's graveyard. */
#define PS5_ZC_MAX_IMAGES 34u

/* The mapped, acquired scanout image as a wlr_buffer: the Wayland global's
 * images and the E2 console oracle share exactly this import path. */
struct ps5_zc_buffer {
    struct wlr_buffer base;
    struct wlr_host_memory_attributes host;
    struct ps5wl_gpud_scanout_ticket *ticket;
    uint64_t handle;
    bool dumb; /* host.data is gpud's window over guest RAM: gpud owns its mapping */
    bool blob; /* gpud-pinned Venus SHM window, sampled as a linear Vulkan image */
    bool storage; /* a tiled image on scattered guest pages: host.data is gpud's mapping of them */
    uint32_t result_seq; /* the commit the backend last answered a scanout test for, and its answer (ps5_scanout_path) */
    unsigned result;
};

struct ps5_zc_image {
    struct ps5_zc_scanout *owner;
    struct wl_resource *resource;
    struct wlr_buffer *buffer;
    struct wlr_scene_buffer *node;
    struct wlr_texture *texture;
    struct wl_list link;
    uint64_t handle;
    int width, height;        /* what of the buffer the guest shows, from its first pixel on: the rest is over its display's edge */
    uint32_t pending_seq;
    uint32_t min_commit_seq;
    bool pending, failed;
    bool importing, orphan;   /* the import service holds a job for this image: it is freed only when that job completes */
    struct { bool valid; uint32_t seq; int32_t x, y, w, h; } early;   /* a present that arrived while the image was still importing */
    bool composed;            /* the commit listener saw this frame's commit; done waits for its render */
    uint64_t pending_ns;      /* CLOCK_MONOTONIC when the present arrived (frame watchdog) */
    bool stall_reported;
    uint32_t render_seq;      /* that commit's sequence */
    struct zc_grave grave;    /* links the destroyed image while an in-flight render may sample it: no allocation can fail there */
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

/* The release of a scanout buffer: unmap its direct memory and let gpud drop its ticket (blocking calls: the import service runs them). */
struct zc_release_job {
    struct ps5wl_gpud_scanout_ticket *ticket;
    void *data;
    size_t size;
    uint64_t handle;
    bool unmap;
};
static void zc_release_do(const struct zc_release_job *job) {
    if (job->unmap) {
        int rc = sceKernelMunmap(job->data, job->size);
        if (rc) {
            /* A live GPU import may still reference these physical pages.
             * Retain gpud's ticket rather than reuse an unverified mapping. */
            atomic_fetch_add_explicit(&zc_unmap_failed, 1, memory_order_relaxed);
            ps5log("zero-copy image unmap failed handle=%llu rc=%#x; retaining gpud pin",
                (unsigned long long)job->handle, rc);
            return;
        }
    }
    if (job->ticket) ps5wl_gpud_scanout_release(job->ticket);
}
static void zc_release_work(void *p) {
    zc_release_do(p);
    free(p);
}

static void zc_buffer_destroy(struct wlr_buffer *base) {
    struct ps5_zc_buffer *buffer = zc_buffer_from(base);
    wlr_buffer_finish(base); /* renderer addons free VkImage/VkMemory first */
    const struct zc_release_job local = { buffer->ticket, buffer->host.data, buffer->host.size, buffer->handle,
        buffer->host.data && !buffer->dumb && !buffer->blob && !buffer->storage };
    free(buffer);
    struct zc_release_job *job = zc_release_svc ? malloc(sizeof(*job)) : NULL;
    if (job) {
        *job = local;
        if (ps5_import_svc_submit(zc_release_svc, zc_release_work, NULL, job)) return;
        free(job);
    }
    zc_release_do(&local);       /* no service, or its queue is full: here, as it always was */
}

static const struct wlr_buffer_impl zc_buffer_impl = {
    .destroy = zc_buffer_destroy,
    .get_host_memory = zc_buffer_get_host_memory,
};

bool ps5_zc_buffer_scanout(struct wlr_buffer *base, struct ps5_scanout_image *out) {
    if (base->impl != &zc_buffer_impl) return false;
    const struct ps5_zc_buffer *buffer = zc_buffer_from(base);
    *out = (struct ps5_scanout_image){
        .data = buffer->host.data, .bytes = buffer->host.size,
        .width = (uint32_t)base->width, .height = (uint32_t)base->height,
        .format = buffer->host.format == DRM_FORMAT_XBGR8888 ? PS5_VO_RGBA8 : PS5_VO_BGRA8,
        .linear = buffer->dumb || buffer->blob || buffer->host.vk_tiling != VK_IMAGE_TILING_OPTIMAL,
        .scattered = buffer->storage,
    };
    return true;
}

void ps5_zc_buffer_scanout_result(struct wlr_buffer *base, uint32_t commit_seq, unsigned path) {
    if (base->impl != &zc_buffer_impl) return;
    struct ps5_zc_buffer *buffer = zc_buffer_from(base);
    buffer->result_seq = commit_seq;
    buffer->result = path;
}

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
    /* The buffer is the whole image; the caller shows its first width x height pixels. */
    if (desc[DESC_WIDTH] < width || desc[DESC_HEIGHT] < height ||
            desc[DESC_WIDTH] > INT_MAX || desc[DESC_HEIGHT] > INT_MAX) {
        ps5log("zero-copy descriptor refused handle=%llu: %ux%u of a %ux%u image", (unsigned long long)handle, width, height,
            desc[DESC_WIDTH], desc[DESC_HEIGHT]);
        *error = EINVAL;
        free(buffer);
        return NULL;
    }
    width = desc[DESC_WIDTH];
    height = desc[DESC_HEIGHT];
    /* The wire descriptor is an untrusted claim until gpud matches every word
     * against a live export and pins it with an independent reference. */
    PCOMP_START(pf_acquire);
    rc = ps5wl_gpud_scanout_acquire(handle, desc, DESC_WORDS, &buffer->ticket);
    PCOMP_END(COMP_ZC_ACQUIRE, pf_acquire, handle, DESC_WORDS,
        (uint32_t)(rc ? rc : !buffer->ticket ? EPROTO : 0));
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
    if (ps5_zc_desc_is_blob(desc)) {
        size_t window_bytes = 0;
        const void *window = ps5wl_gpud_scanout_window(buffer->ticket, &window_bytes);
        unsigned bad = ps5_zc_desc_check_blob(desc, width, height);
        if (!bad && (!window || (uintptr_t)window != (uintptr_t)words64(desc + DESC_PHYS) ||
                window_bytes != (size_t)words64(desc + DESC_EXTENT)))
            bad = 20;
        if (bad) {
            ps5log("zero-copy Venus blob descriptor refused handle=%llu reason=%u",
                   (unsigned long long)handle, bad);
            *error = EINVAL;
            ps5wl_gpud_scanout_release(buffer->ticket);
            free(buffer);
            return NULL;
        }
        buffer->blob = true;
        buffer->host = (struct wlr_host_memory_attributes){
            .data = (void *)window, .size = window_bytes,
            .format = DRM_FORMAT_XRGB8888, .sampled_image = true,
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
    uint64_t extent = words64(desc + DESC_EXTENT);
    void *mapped = NULL;
    unsigned bad;
    if (ps5_zc_desc_is_storage(desc)) {
        size_t window_bytes = 0;
        mapped = (void *)ps5wl_gpud_scanout_window(buffer->ticket, &window_bytes);
        bad = ps5_zc_desc_check_storage(desc, width, height);
        if (!bad && ((uintptr_t)mapped != (uintptr_t)words64(desc + DESC_PHYS) || window_bytes != (size_t)extent))
            bad = 20;
        buffer->storage = true;
    } else {
        bad = ps5_zc_desc_check(desc, width, height);
    }
    if (bad) {
        ps5log("zero-copy descriptor refused handle=%llu reason=%u", (unsigned long long)handle, bad);
        *error = EINVAL;
        ps5wl_gpud_scanout_release(buffer->ticket);
        free(buffer);
        return NULL;
    }
    if (!buffer->storage) {
        const uint64_t physical = words64(desc + DESC_PHYS);
        const uint32_t alignment = desc[DESC_ALIGNMENT];
        PCOMP_START(pf_map);
        /* VideoOut is given this address itself (direct scanout): map it as our own buffers are, or at least as VideoOut needs it, where the memory allows it. */
        const uint32_t wanted = physical % PS5_SCANOUT_ALIGNMENT == 0 ? PS5_SCANOUT_ALIGNMENT : physical % PS5_VO_ALIGNMENT == 0 ? PS5_VO_ALIGNMENT : 0;
        rc = sceKernelMapDirectMemory(&mapped, (size_t)extent, 0x33, 0, (intptr_t)physical, wanted > alignment ? wanted : alignment);
        PCOMP_END(COMP_ZC_MAP, pf_map, handle, extent, (uint32_t)(rc ? rc : !mapped ? ENOMEM : 0));
        if (rc || !mapped) {
            *error = rc ? EIO : ENOMEM;
            ps5wl_gpud_scanout_release(buffer->ticket);
            free(buffer);
            return NULL;
        }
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

#if PS5WL_ZC_TRACE
static void zc_trace_event(struct ps5_zc_scanout *owner, char kind, uint64_t handle, uint32_t seq, uint32_t arg) {
    struct zc_trace *t = &owner->trace;
    t->ring[t->head] = (struct zc_trace_event){zc_trace_ms(), kind, (uint32_t)(handle >> 16), seq,
        owner->output ? owner->output->commit_seq : 0, arg};
    t->head = (t->head + 1) % ZC_TRACE_RING;
    if (t->count < ZC_TRACE_RING) t->count++;
    switch (kind) {
    case ZT_CREATE: t->creates++; if (owner->imported + 1 > t->max_imported) t->max_imported = owner->imported + 1; break;
    case ZT_PRESENT: t->presents++; break;
    case ZT_DONE: t->dones++; break;
    case ZT_SUPERSEDED: t->superseded++; break;
    case ZT_SWITCH: t->switches++; break;
    case ZT_DESTROY: t->destroys++; break;
    case ZT_FAIL: t->fails++; if (arg == EBUSY) t->ebusy++; break;
    case ZT_DROP: t->dropped_pending++; break;
    }
}
#define ZT(owner, kind, handle, seq, arg) zc_trace_event((owner), (kind), (handle), (seq), (arg))
static int zc_trace_report(void *data) {
    struct ps5_zc_scanout *owner = data;
    struct zc_trace *t = &owner->trace;
    char line[900];
    int n = snprintf(line, sizeof(line),
        "zc-trace 15s creates=%u presents=%u dones=%u superseded=%u switches=%u destroys=%u fails=%u(ebusy=%u) dropped_pending=%u imported=%u max_imported=%u events(last %u, ms/kind/handle/seq/commit/arg):",
        t->creates, t->presents, t->dones, t->superseded, t->switches, t->destroys, t->fails, t->ebusy,
        t->dropped_pending, owner->imported, t->max_imported, t->count);
    unsigned first = (t->head + ZC_TRACE_RING - t->count) % ZC_TRACE_RING;
    for (unsigned i = 0; i < t->count && n > 0 && n < (int)sizeof(line) - 48; i++) {
        const struct zc_trace_event *e = &t->ring[(first + i) % ZC_TRACE_RING];
        n += snprintf(line + n, sizeof(line) - (size_t)n, " %u/%c/%u/%u/%u/%u", e->ms % 100000u, e->kind, e->handle, e->seq, e->commit, e->arg);
    }
    ps5log("%s", line);
    t->creates = t->presents = t->dones = t->superseded = t->switches = t->destroys = t->fails = t->dropped_pending = t->ebusy = 0;
    t->max_imported = owner->imported;
    wl_event_source_timer_update(t->timer, 15000);
    return 0;
}
/* Host tests print the trace on demand. */
void ps5_zc_scanout_trace_report(struct ps5_zc_scanout *owner) { zc_trace_report(owner); }
#else
#define ZT(owner, kind, handle, seq, arg) ((void)0)
#endif

static void zc_free_image_memory(struct ps5_zc_scanout *owner, struct wlr_texture *texture, struct wlr_buffer *buffer) {
    if (texture) wlr_texture_destroy(texture);
    if (buffer) {
        wlr_buffer_drop(buffer);
        owner->imported--;
        atomic_fetch_add_explicit(&zc_destroyed, 1, memory_order_relaxed);
    }
}

static void image_fail(struct ps5_zc_image *image, uint32_t reason) {
    if (image->failed) return;
    image->failed = true;
    atomic_fetch_add_explicit(&zc_failed, 1, memory_order_relaxed);
    if (image->pending) PDISP_ZC_DROP(image->handle);
    image->pending = false;
    ZT(image->owner, ZT_FAIL, image->handle, 0, reason);
    if (image->node) wlr_scene_node_set_enabled(&image->node->node, false);
    ps5log("zero-copy scanout failed handle=%llu reason=%u", (unsigned long long)image->handle, reason);
    ps5_zc_image_send_failed(image->resource, reason);
}

static void guest_scene_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct ps5_zc_scanout *owner = wl_container_of(listener, owner, guest_scene_destroy);
    owner->guest_scene = NULL;
    wl_list_remove(&listener->link);
    wl_list_init(&listener->link);
}

void ps5_zc_scanout_guest_commit(struct ps5_zc_scanout *owner,
        struct wlr_scene_tree *guest_scene, const struct wlr_surface_state *state) {
    if (owner->guest_scene != guest_scene) {
        wl_list_remove(&owner->guest_scene_destroy.link);
        owner->guest_scene = guest_scene;
        wl_signal_add(&guest_scene->node.events.destroy, &owner->guest_scene_destroy);
        if (owner->active && !owner->active->failed)
            wlr_scene_node_set_enabled(&guest_scene->node, false);
    }
    /* wlroots may upload damage into an existing texture and clear the
     * transient current.buffer before emitting the commit signal. The
     * applied buffer size survives that path and is zero on a detach. */
    if (!(state->committed & WLR_SURFACE_STATE_BUFFER) ||
            !wlr_surface_state_has_buffer(state))
        return;
    if (owner->active) {
        struct ps5_zc_image *image = owner->active;
        if (image->pending && !image->composed) {
            ZT(owner, ZT_SUPERSEDED, image->handle, image->pending_seq, 0);
            PDISP_ZC_SUPERSEDED();
        }
        if (image->node)
            wlr_scene_node_set_enabled(&image->node->node, false);
        owner->active = NULL;
    }
    wlr_scene_node_set_enabled(&guest_scene->node, true);
}

/* KMS plane scaling: the guest image fills the output, aspect preserved (centered bars only if the aspects differ). */
void ps5_zc_fit(int bw, int bh, int ow, int oh, int *x, int *y, int *w, int *h) {
    if ((int64_t)ow * bh <= (int64_t)oh * bw) { *w = ow; *h = (int)((int64_t)bh * ow / bw); }
    else { *h = oh; *w = (int)((int64_t)bw * oh / bh); }
    *x = (ow - *w) / 2;
    *y = (oh - *h) / 2;
}

static void image_present(struct wl_client *client, struct wl_resource *resource,
        uint32_t seq, int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)client;
    PS5_SAFETY_MARK_CALLBACK("zc_image_present");
    PDISP_DECL_NOW(pdisp_t_recv)
#if PS5WL_PF && PS5WL_DISPLAY_PIPE
    const uint64_t pf_recv = pdisp_t_recv;
#else
    PCOMP_START(pf_recv);
#endif
    struct ps5_zc_image *image = wl_resource_get_user_data(resource);
    struct ps5_zc_scanout *owner = image->owner;
    if (image->importing) {
        /* The import is still running on the service thread: the present is applied the moment the image is ready (frames stay in order). */
        image->early.valid = true; image->early.seq = seq; image->early.x = x; image->early.y = y;
        image->early.w = width; image->early.h = height;
        return;
    }
    if (image->failed || !image->buffer) return;
    PCOMP_AT(COMP_ZC_RECV, pf_recv, seq, image->handle, !zc_buffer_from(image->buffer)->dumb);
    if (image->pending || !owner->output || width <= 0 || height <= 0 ||
            x < 0 || y < 0 || x > image->width - width ||
            y > image->height - height) {
        PDISP_ZC_PRESENT_FAILED();
        image_fail(image, image->pending ? EBUSY : EINVAL);
        return;
    }
    ps5_backend_guest_present(owner->output->backend);
    /* Another image takes the screen: the old one stays valid (the core caches
     * several and flips between them); only its scene node is hidden. A frame
     * of the old image still pending was superseded, never shown: it is
     * completed by the same commit that shows this one (output_commit). */
    if (owner->active && owner->active != image) {
        ZT(owner, ZT_SWITCH, image->handle, seq, (uint32_t)(owner->active->handle >> 16));
        if (owner->active->pending) ZT(owner, ZT_SUPERSEDED, owner->active->handle, owner->active->pending_seq, 0);
        if (owner->active->pending) PDISP_ZC_SUPERSEDED();
        if (owner->active->node)
            wlr_scene_node_set_enabled(&owner->active->node->node, false);
    }
    /* The position of cached nodes relative to the guest's wl_shm node
     * depends on import and focus order. Hide SHM, not just the old ZC
     * image, so a stale opaque buffer cannot cover the new frame. */
    if (owner->guest_scene && owner->guest_scene->node.enabled)
        wlr_scene_node_set_enabled(&owner->guest_scene->node, false);
    owner->active = image;
    ZT(owner, ZT_PRESENT, image->handle, seq, 0);
    pixman_region32_t damage;
    pixman_region32_init_rect(&damage, x, y, width, height);
    {
        int ow, oh, fx, fy, fw, fh;
        wlr_output_effective_resolution(owner->output, &ow, &oh);
        if (ow > 0 && oh > 0) {
            ps5_zc_fit(image->width, image->height, ow, oh, &fx, &fy, &fw, &fh);
            wlr_scene_node_set_position(&image->node->node, fx, fy);
            wlr_scene_buffer_set_dest_size(image->node, fw, fh);
        }
    }
    wlr_scene_node_set_enabled(&image->node->node, true);
    wlr_scene_buffer_set_buffer_with_damage(image->node, image->buffer, &damage);
    pixman_region32_fini(&damage);
    image->pending_seq = seq;
    image->min_commit_seq = owner->output->commit_seq + 1;
    image->pending = true;
    image->pending_ns = zc_now_ns();
    image->stall_reported = false;
    image->composed = false;
    PDISP_ZC_PRESENT(pdisp_t_recv, seq, image->handle, !zc_buffer_from(image->buffer)->dumb);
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
    if (image->importing) { image->orphan = true; return; }     /* the import job frees it */
    if (image->pending) PDISP_ZC_DROP(image->handle);
    image->pending = false;
    if (image->node) {
        wlr_scene_node_destroy(&image->node->node);
        image->node = NULL;
    }
    ZT(image->owner, ZT_DESTROY, image->handle, 0, image->pending);
    if (image->pending) ZT(image->owner, ZT_DROP, image->handle, image->pending_seq, 0);
    /* The pair of "zero-copy image imported": the guest released the resource (the core drops a cached image when its resource is unreferenced). deferred = freed when
     * the render in flight completes; imported is the count before this image goes (it is still held until then). */
    ps5log("zero-copy image destroyed handle=%llu deferred=%d imported=%u graveyard=%u",
        (unsigned long long)image->handle,
        image->owner->render_inflight && (image->texture || image->buffer),
        image->owner->imported, atomic_load_explicit(&zc_graveyard, memory_order_relaxed));
    if (image->owner->render_inflight && (image->texture || image->buffer)) {
        /* the render in flight may still sample this image: release it, and the image, when that render completes */
        image->grave = (struct zc_grave){ .next = image->owner->graveyard, .texture = image->texture, .buffer = image->buffer };
        image->owner->graveyard = &image->grave;
        atomic_fetch_add_explicit(&zc_graveyard, 1, memory_order_relaxed);
        return;
    }
    zc_free_image_memory(image->owner, image->texture, image->buffer);
    free(image);
}

/* ---- create_image: the import runs on the service thread ---------------------------------------------------------------------------------- */
struct zc_import_job {
    struct ps5_zc_image *image;
    uint64_t handle;
    uint32_t desc[DESC_WORDS];
    uint32_t width, height;
    struct wlr_buffer *buffer;
    int error;
};

static void zc_import_work(void *p) {
    struct zc_import_job *job = p;
    job->buffer = ps5_zc_buffer_create(job->handle, job->desc, DESC_WORDS, job->width, job->height, &job->error);
}

/* The wlroots thread: the buffer (or its error) arrived; the rest of the import is wlroots work. */
static void image_complete_import(struct ps5_zc_image *image, struct wlr_buffer *buffer, int error) {
    struct ps5_zc_scanout *owner = image->owner;
    /* Unlike host-memory linux-dmabuf commits, this private protocol already
     * supplies producer-visible presents. Import only acquires a generation
     * ticket here; frame sampling and release are ordered by present/done. */
    if (image->failed) { if (buffer) wlr_buffer_drop(buffer); return; }     /* failed (output gone) while importing */
    if (!buffer) { image_fail(image, error ? (uint32_t)error : EPROTO); return; }
    image->buffer = buffer;
    owner->imported++;
    atomic_fetch_add_explicit(&zc_created, 1, memory_order_relaxed);
    PCOMP_START(pf_import);
    image->texture = wlr_texture_from_buffer(owner->renderer, image->buffer);
    PCOMP_END(COMP_ZC_IMPORT, pf_import, image->handle,
        zc_buffer_from(image->buffer)->host.size, image->texture != NULL);
    if (!image->texture) { image_fail(image, EINVAL); return; }
    if (zc_buffer_from(image->buffer)->blob)
        PCOMP_EVENT(COMP_ZC_BLOB_IMPORT, image->handle,
                    zc_buffer_from(image->buffer)->host.size, image->texture != NULL);
    image->node = wlr_scene_buffer_create(&owner->scene->tree, NULL);
    if (!image->node) { image_fail(image, ENOMEM); return; }
    if (image->width != buffer->width || image->height != buffer->height)
        wlr_scene_buffer_set_source_box(image->node, &(struct wlr_fbox){ .width = image->width, .height = image->height });
    wlr_scene_node_set_enabled(&image->node->node, false);
    ZT(owner, ZT_CREATE, image->handle, 0, 0);
    ps5log("zero-copy image imported handle=%llu %ux%u extent=%zu",
        (unsigned long long)image->handle, image->buffer->width, image->buffer->height,
        zc_buffer_from(image->buffer)->host.size);
    if (image->early.valid) {
        const uint32_t seq = image->early.seq;
        const int32_t x = image->early.x, y = image->early.y, w = image->early.w, h = image->early.h;
        image->early.valid = false;
        image_present(NULL, image->resource, seq, x, y, w, h);
    }
}

static void zc_import_done(void *p) {
    struct zc_import_job *job = p;
    struct ps5_zc_image *image = job->image;
    image->owner->importing--;
    image->importing = false;
    if (image->orphan) {       /* the guest destroyed the image while it was importing */
        if (job->buffer) wlr_buffer_drop(job->buffer);
        free(image);
        free(job);
        return;
    }
    image_complete_import(image, job->buffer, job->error);
    free(job);
}

static int zc_import_ready(int fd, uint32_t mask, void *data) {
    PS5_SAFETY_MARK_CALLBACK("zc_import_ready");
    struct ps5_zc_scanout *owner = data;
    (void)fd; (void)mask;
    ps5_import_svc_dispatch(owner->svc);
    return 0;
}

static void zc_import_thread_init(void) {
    if (ps5_safety_thread_stack(9)) ps5log("import service sigaltstack failed errno=%d", errno);
}

static void create_image(struct wl_client *client, struct wl_resource *resource,
        uint32_t id, uint32_t handle_lo, uint32_t handle_hi,
        uint32_t width, uint32_t height, struct wl_array *raw) {
    PS5_SAFETY_MARK_CALLBACK("zc_image_create");
    struct ps5_zc_scanout *owner = ((struct zc_clock_client *)wl_resource_get_user_data(resource))->owner;
    struct ps5_zc_image *image = calloc(1, sizeof(*image));
    if (!image) { wl_client_post_no_memory(client); return; }
    image->resource = wl_resource_create(client, &ps5_zc_image_interface, 1, id);
    if (!image->resource) { free(image); wl_client_post_no_memory(client); return; }
    image->owner = owner;
    image->handle = (uint64_t)handle_lo | ((uint64_t)handle_hi << 32);
    image->width = (int)width;
    image->height = (int)height;
    wl_list_insert(&owner->images, &image->link);
    wl_resource_set_implementation(image->resource, &image_impl, image, image_destroy_resource);

    if (!raw || raw->size != DESC_WORDS * sizeof(uint32_t) || !raw->data) {
        image_fail(image, EINVAL); return;
    }
    if (!owner->output) { image_fail(image, ENODEV); return; }
    if (owner->imported + owner->importing >= PS5_ZC_MAX_IMAGES) {
        image_fail(image, EAGAIN);
        return;
    }
    struct zc_import_job *job = calloc(1, sizeof(*job));
    if (!job) { image_fail(image, ENOMEM); return; }
    job->image = image;
    job->handle = image->handle;
    memcpy(job->desc, raw->data, sizeof(job->desc));
    job->width = width;
    job->height = height;
    image->importing = true;
    owner->importing++;
    /* The wire descriptor is an untrusted claim until gpud matches every word against a live export and pins it with an independent reference:
     * that (gpud's scanout lock) and the direct-memory map happen on the import service's thread. */
    if (owner->svc && ps5_import_svc_submit(owner->svc, zc_import_work, zc_import_done, job)) return;
    zc_import_work(job);       /* no service, or its queue is full: the import runs here, as it always did */
    zc_import_done(job);
}

static const struct ps5_zc_scanout_interface scanout_impl = {
    .create_image = create_image,
};

static void clock_client_destroy(struct wl_resource *resource) {
    struct zc_clock_client *clock = wl_resource_get_user_data(resource);
    wl_list_remove(&clock->link);
    free(clock);
}

static void videoout_vblank(void *data, uint64_t host_ns) {
    struct ps5_zc_scanout *owner = data;
    const uint64_t guest_ns = ps5_guest_clock_vblank_ns(host_ns);
    struct zc_clock_client *clock;
    if (!guest_ns) return;
    wl_list_for_each(clock, &owner->clock_clients, link)
        if (wl_resource_get_version(clock->resource) >= 2)
            ps5_zc_scanout_send_vblank(clock->resource, (uint32_t)guest_ns,
                                       (uint32_t)(guest_ns >> 32));
}

static void bind_scanout(struct wl_client *client, void *data,
        uint32_t version, uint32_t id) {
    PS5_SAFETY_MARK_CALLBACK("zc_scanout_bind");
    struct wl_resource *resource = wl_resource_create(client,
        &ps5_zc_scanout_interface, version, id);
    if (!resource) { wl_client_post_no_memory(client); return; }
    struct zc_clock_client *clock = calloc(1, sizeof(*clock));
    if (!clock) { wl_resource_destroy(resource); wl_client_post_no_memory(client); return; }
    clock->owner = data;
    clock->resource = resource;
    wl_list_insert(&clock->owner->clock_clients, &clock->link);
    wl_resource_set_implementation(resource, &scanout_impl, clock, clock_client_destroy);
}

/* Which path this commit's guest frame took, counted, and logged when it changes. */
static void note_path(struct ps5_zc_scanout *owner, const struct wlr_output_state *state, uint32_t commit_seq) {
    const struct ps5_zc_image *image = owner->active;
    enum ps5_scanout_path path;
    if (image && image->buffer && !image->failed) {
        const struct ps5_zc_buffer *buffer = zc_buffer_from(image->buffer);
        bool cursor = false;
        struct wlr_output_cursor *c;
        wl_list_for_each(c, &owner->output->cursors, link)
            cursor |= c->enabled && c->visible && c != owner->output->hardware_cursor;
        if (state->buffer == image->buffer) path = PS5_PATH_DIRECT;
        else if (cursor) path = PS5_PATH_CURSOR;
        else if (buffer->result_seq == commit_seq && buffer->result != PS5_PATH_DIRECT) path = (enum ps5_scanout_path)buffer->result;
        else path = PS5_PATH_OVERLAY;       /* the scene did not even offer the image: something else is on screen with it */
    } else if (owner->guest_scene && owner->guest_scene->node.enabled) {
        path = PS5_PATH_NOT_IMAGE;
    } else {
        return;
    }
    atomic_fetch_add_explicit(&zc_paths[path], 1, memory_order_relaxed);
    unsigned suppressed = 0;
    if (!ps5_path_note(&owner->paths, path, zc_now_ns(), &suppressed)) return;
    ps5log("scanout path=%s%s commit=%u suppressed=%u", path == PS5_PATH_DIRECT ? "direct" : "composited reason=",
        path == PS5_PATH_DIRECT ? "" : ps5_scanout_path_name(path), commit_seq, suppressed);
}

static void image_done(struct ps5_zc_image *image, uint32_t commit_seq) {
    image->pending = false;
    image->composed = false;
    ZT(image->owner, ZT_DONE, image->handle, image->pending_seq, commit_seq);
    ps5_zc_image_send_done(image->resource, image->pending_seq);
    PCOMP_EVENT(COMP_ZC_DONE, commit_seq, image->pending_seq, image->handle);
    PDISP_ZC_DONE(image->handle, image->pending_seq);
}

/* `done` of frame N is the guest's page flip: it may then rewrite any buffer it showed before N, never N itself before the `done` of the frame after it.  So N is
 * answered as soon as nothing older is still read, which for a commit is usually at once: the flip before it has completed, so the render before it has too, and
 * N's own read (this commit's render pass, submitted without a CPU wait, wlroots patch 0005) goes on while the guest draws N+1.  The next frame cannot be committed,
 * and so not answered, before N's render has completed and N has flipped: the guest runs at most one frame ahead.  Not at once, but when the backend says the commit is
 * done (ps5_zc_scanout_render_complete; direct_scanout.h, ps5_done_*):
 *   - a guest image is on screen itself (the display reads it until this commit's flip);
 *   - the render before this one never completed (failed wait: no proof);
 *   - the frame is in the same image as the one before (the guest draws into what it shows: it could rewrite N while N is read).
 * The composed buffer stays held through the flip by the backend; answering at the flip instead capped a guest that waits for done at ~30 Hz (present -> done 28.5 ms
 * average). */
static void output_commit(struct wl_listener *listener, void *event_data) {
    PS5_SAFETY_MARK_CALLBACK("zc_output_commit");
    struct ps5_zc_scanout *owner = wl_container_of(listener, owner, output_commit);
    const struct wlr_output_event_commit *event = event_data;
    if (event->output != owner->output || !(event->state->committed & WLR_OUTPUT_STATE_BUFFER)) return;
    const uint32_t commit_seq = owner->output->commit_seq;
    PDISP_ZC_COMMIT_BEGIN(commit_seq);
    note_path(owner, event->state, commit_seq);
    const bool older_read = owner->direct_on_screen || owner->render_inflight;
    owner->direct_on_screen = event->state->buffer->impl == &zc_buffer_impl;
    owner->render_inflight = true;
    struct ps5_zc_image *image;
    wl_list_for_each(image, &owner->images, link) {
        if (image->pending && !image->composed &&
                (int32_t)(commit_seq - image->min_commit_seq) >= 0) {
            image->composed = true;
            image->render_seq = commit_seq;
            PCOMP_EVENT(COMP_ZC_BIND, commit_seq, image->pending_seq, image == owner->active);
            const bool redrawn = image->handle == owner->last_frame;
            owner->last_frame = image->handle;
            if (!older_read && !redrawn)
                image_done(image, commit_seq);
        }
    }
}

void ps5_zc_scanout_render_complete(struct ps5_zc_scanout *owner, uint32_t commit_seq) {
    PS5_SAFETY_MARK_CALLBACK("zc_render_complete");
    struct ps5_zc_image *image;
    wl_list_for_each(image, &owner->images, link) {
        if (image->pending && image->composed && (int32_t)(commit_seq - image->render_seq) >= 0)
            image_done(image, commit_seq);
    }
    owner->render_inflight = false;
    while (owner->graveyard) {
        struct zc_grave *grave = owner->graveyard;
        struct ps5_zc_image *dead = wl_container_of(grave, dead, grave);
        owner->graveyard = grave->next;
        atomic_fetch_sub_explicit(&zc_graveyard, 1, memory_order_relaxed);
        zc_free_image_memory(owner, grave->texture, grave->buffer);
        free(dead);
    }
}

void ps5_zc_scanout_off(struct ps5_zc_scanout *owner) {
    if (!owner->output) return;
    ps5_backend_set_vblank(owner->backend, NULL, NULL);
    wl_list_remove(&owner->output_commit.link);
    wl_list_remove(&owner->output_destroy.link);
    wl_list_init(&owner->output_commit.link);
    wl_list_init(&owner->output_destroy.link);
    owner->output = NULL;
    struct ps5_zc_image *image;
    wl_list_for_each(image, &owner->images, link) image_fail(image, ENODEV);
}

static void output_destroy(struct wl_listener *listener, void *event_data) {
    PS5_SAFETY_MARK_CALLBACK("zc_output_destroy");
    (void)event_data;
    struct ps5_zc_scanout *owner = wl_container_of(listener, owner, output_destroy);
    ps5_zc_scanout_off(owner);
}

static void new_output(struct wl_listener *listener, void *data) {
    PS5_SAFETY_MARK_CALLBACK("zc_new_output");
    struct ps5_zc_scanout *owner = wl_container_of(listener, owner, new_output);
    if (owner->output) return; /* PS5 VideoOut has exactly one output. */
    owner->output = data;
    wl_signal_add(&owner->output->events.commit, &owner->output_commit);
    wl_signal_add(&owner->output->events.destroy, &owner->output_destroy);
    ps5_backend_set_vblank(owner->backend, videoout_vblank, owner);
}

/* Per-frame stall watchdog.  The guest's flush fence id is the frame's sequence id on the core side; the core's present(seq) is this protocol's `seq` (printed as seq=, the core's frame-stall
 * line carries it as img_seq=).  A present that has not been answered 100 ms after it arrived is reported once with the stage it sits in and the thread/primitive that stage waits on; the
 * backend reports a VideoOut commit/flip that is pending for 100 ms the same way (ps5_backend_stall_report). */
#define PS5_ZC_STALL_TICK_MS 50
unsigned ps5_zc_scanout_stall_report(struct ps5_zc_scanout *owner, uint64_t now_ns, uint64_t limit_ns) {
    unsigned n = 0;
    struct ps5_zc_image *image;
    wl_list_for_each(image, &owner->images, link) {
        if (!image->pending || image->stall_reported || !image->pending_ns || now_ns < image->pending_ns ||
                now_ns - image->pending_ns < limit_ns)
            continue;
        image->stall_reported = true;
        n++;
        ps5log("frame-stall seq=%u handle=%llx stage=%s age_ms=%llu output_commit_seq=%u min_commit_seq=%u render_seq=%u active=%d render_inflight=%d "
               "waiting_on=%s",
            image->pending_seq, (unsigned long long)image->handle,
            !image->composed ? "present-not-composed" : "composed-render-not-complete",
            (unsigned long long)((now_ns - image->pending_ns) / 1000000ull),
            owner->output ? owner->output->commit_seq : 0, image->min_commit_seq, image->render_seq,
            image == owner->active, owner->render_inflight,
            !image->composed ? "a wl output frame + output commit after this present (main wl loop: output_frame/scene damage; an in-flight flip blocks the commit)"
                             : "the render-wait worker (vkWaitSemaphores on the commit's timeline point) and render_ready on the main loop");
    }
    return n;
}

static int zc_stall_tick(void *data) {
    struct ps5_zc_scanout *owner = data;
    const uint64_t now = zc_now_ns();
    ps5_zc_scanout_stall_report(owner, now, 100000000ull);
    ps5_backend_stall_report(owner->backend, now);
    if (owner->stall_timer) wl_event_source_timer_update(owner->stall_timer, PS5_ZC_STALL_TICK_MS);
    return 0;
}

struct ps5_zc_scanout *ps5_zc_scanout_create(struct wl_display *display,
        struct wlr_backend *backend, struct wlr_renderer *renderer,
        struct wlr_scene *scene) {
    struct ps5_zc_scanout *owner = calloc(1, sizeof(*owner));
    if (!owner) return NULL;
    owner->display = display;
    owner->backend = backend;
    wl_list_init(&owner->clock_clients);
    owner->scene = scene;
    owner->renderer = renderer;
    wl_list_init(&owner->images);
    wl_list_init(&owner->output_commit.link);
    wl_list_init(&owner->output_destroy.link);
    wl_list_init(&owner->guest_scene_destroy.link);
    owner->guest_scene_destroy.notify = guest_scene_destroy;
    ps5_path_init(&owner->paths);
    owner->new_output.notify = new_output;
    owner->output_commit.notify = output_commit;
    owner->output_destroy.notify = output_destroy;
    wl_signal_add(&backend->events.new_output, &owner->new_output);
    owner->svc = ps5_import_svc_create(zc_import_thread_init);
    if (owner->svc) {
        owner->svc_source = wl_event_loop_add_fd(wl_display_get_event_loop(display), ps5_import_svc_event_fd(owner->svc),
            WL_EVENT_READABLE, zc_import_ready, owner);
        if (owner->svc_source) {
            zc_release_svc = owner->svc;
        } else {
            ps5_import_svc_destroy(owner->svc);
            owner->svc = NULL;
        }
    }
    if (!owner->svc) ps5log("zero-copy import service unavailable: imports run on the wlroots thread");
#if PS5WL_ZC_TRACE
    owner->trace.timer = wl_event_loop_add_timer(wl_display_get_event_loop(display), zc_trace_report, owner);
    if (owner->trace.timer) wl_event_source_timer_update(owner->trace.timer, 15000);
#endif
    owner->stall_timer = wl_event_loop_add_timer(wl_display_get_event_loop(display), zc_stall_tick, owner);
    if (owner->stall_timer) wl_event_source_timer_update(owner->stall_timer, PS5_ZC_STALL_TICK_MS);
    owner->global = wl_global_create(display, &ps5_zc_scanout_interface, 2,
        owner, bind_scanout);
    if (!owner->global) {
        wl_list_remove(&owner->new_output.link);
        free(owner);
        return NULL;
    }
    return owner;
}

void ps5_zc_scanout_set_renderer(struct ps5_zc_scanout *owner, struct wlr_renderer *renderer, bool keep_old) {
    owner->renderer = renderer;
    struct ps5_zc_image *image;
    wl_list_for_each(image, &owner->images, link) {
        if (!image->buffer || !image->texture) continue;   /* a failed image keeps its buffer and texture until it is destroyed: it follows too */
        struct wlr_texture *old = image->texture;
        image->texture = wlr_texture_from_buffer(renderer, image->buffer);
        if (!keep_old) wlr_texture_destroy(old);
        if (!image->texture) image_fail(image, EINVAL);
    }
}

void ps5_zc_scanout_destroy(struct ps5_zc_scanout *owner) {
    if (!owner) return;
    ps5_backend_set_vblank(owner->backend, NULL, NULL);
    while (!wl_list_empty(&owner->clock_clients)) {
        struct zc_clock_client *clock = wl_container_of(owner->clock_clients.next, clock, link);
        wl_resource_destroy(clock->resource);
    }
    wl_list_remove(&owner->guest_scene_destroy.link);
    while (!wl_list_empty(&owner->images)) {
        struct ps5_zc_image *image = wl_container_of(owner->images.next, image, link);
        wl_resource_destroy(image->resource);
    }
    /* Every image is gone (an importing one is an orphan the service frees): stop the service, deliver what it finished. */
    zc_release_svc = NULL;
    if (owner->svc) {
        ps5_import_svc_stop(owner->svc);
        ps5_import_svc_dispatch(owner->svc);
        if (owner->svc_source) wl_event_source_remove(owner->svc_source);
        ps5_import_svc_destroy(owner->svc);
        owner->svc = NULL;
    }
    while (owner->graveyard) {
        struct zc_grave *grave = owner->graveyard;
        struct ps5_zc_image *dead = wl_container_of(grave, dead, grave);
        owner->graveyard = grave->next;
        atomic_fetch_sub_explicit(&zc_graveyard, 1, memory_order_relaxed);
        zc_free_image_memory(owner, grave->texture, grave->buffer);
        free(dead);
    }
    if (owner->output) {
        wl_list_remove(&owner->output_commit.link);
        wl_list_remove(&owner->output_destroy.link);
    }
    wl_list_remove(&owner->new_output.link);
    wl_global_destroy(owner->global);
#if PS5WL_ZC_TRACE
    if (owner->trace.timer) wl_event_source_remove(owner->trace.timer);
#endif
    if (owner->stall_timer) wl_event_source_remove(owner->stall_timer);
    free(owner);
}
