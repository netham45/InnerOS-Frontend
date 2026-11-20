/* linux-dmabuf over shared memory (S2): a client that stands in for a Linux guest's Wayland client. Its "dma-buf" is a memfd (the compositor never imports DMA-BUF: it maps the
 * descriptor, like a guest's blob that the LKL bridge sends as its shared-memory object). Prints one marker per step; stdin lines drive it ("swap", "quit").
 *   dmabuf-client [offset_bytes]
 * Checks: feedback names 64-bit main and tranche target devices 0xE280 and offers ARGB8888/XRGB8888 LINEAR; create_immed of a LINEAR buffer is shown
 * (left half color A, right half color B; after "swap" the halves exchange); `create` with a tiled modifier, with a second plane, and with an unoffered format each answer `failed`. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "linux-dmabuf-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#ifdef PS5WL_PS5
#include "../../common/ps5wl-client/ps5wl-client.h"
#include "../../common/ps5log/ps5log.h"
#define printf(...) ps5log(__VA_ARGS__)
#endif

#define W 256
#define H 192
#define STRIDE (W * 4 + 64)      /* padded rows: the compositor must honour the stride */
#define FORMAT_ARGB8888 0x34325241u
#define FORMAT_XRGB8888 0x34325258u
#define FORMAT_NV12 0x3231564eu
#define MOD_LINEAR 0ull
#define MOD_I915_X_TILED 0x0100000000000001ull
#define COLOR_A 0xffc82828u      /* r=200 g=40 b=40 */
#define COLOR_B 0xff28c85au      /* r=40 g=200 b=90 */

struct app {
    struct wl_display *display;
    struct wl_compositor *compositor;
    struct xdg_wm_base *wm;
    struct zwp_linux_dmabuf_v1 *dmabuf;
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    struct wl_buffer *buffer;
    int fd;
    uint8_t *pixels;
    size_t size, offset;
    bool configured, feedback_done, have_main_device, have_target_device, have_argb, have_xrgb, released;
    uint64_t main_device, target_device;
    unsigned created, failed, negative_failures;
    uint32_t table_size;
    int table_fd;
    unsigned tranche_formats;
    uint16_t *tranche_indices;
    size_t tranche_count;
    bool swapped;
};

static void ping(void *d, struct xdg_wm_base *wm, uint32_t serial) { (void)d; xdg_wm_base_pong(wm, serial); }
static const struct xdg_wm_base_listener wm_listener = { .ping = ping };
static void global(void *data, struct wl_registry *registry, uint32_t id, const char *iface, uint32_t version) {
    struct app *a = data;
    if (!strcmp(iface, "wl_compositor")) a->compositor = wl_registry_bind(registry, id, &wl_compositor_interface, 4);
    else if (!strcmp(iface, "xdg_wm_base")) { a->wm = wl_registry_bind(registry, id, &xdg_wm_base_interface, 1); xdg_wm_base_add_listener(a->wm, &wm_listener, a); }
    else if (!strcmp(iface, "zwp_linux_dmabuf_v1")) a->dmabuf = wl_registry_bind(registry, id, &zwp_linux_dmabuf_v1_interface, version < 4 ? version : 4);
}
static void global_remove(void *d, struct wl_registry *r, uint32_t id) { (void)d; (void)r; (void)id; }
static const struct wl_registry_listener registry_listener = { .global = global, .global_remove = global_remove };

static void fb_done(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb) { (void)fb; ((struct app *)data)->feedback_done = true; }
static void fb_format_table(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb, int32_t fd, uint32_t size) {
    (void)fb; struct app *a = data; a->table_fd = fd; a->table_size = size;
}
static void fb_main_device(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb, struct wl_array *device) {
    (void)fb; struct app *a = data;
    assert(device->size == sizeof(uint64_t));
    memcpy(&a->main_device, device->data, sizeof(uint64_t));
    a->have_main_device = true;
}
static void fb_tranche_done(void *d, struct zwp_linux_dmabuf_feedback_v1 *fb) { (void)d; (void)fb; }
static void fb_tranche_target_device(void *d, struct zwp_linux_dmabuf_feedback_v1 *fb, struct wl_array *device) {
    (void)fb; struct app *a = d;
    assert(device->size == sizeof(uint64_t));
    memcpy(&a->target_device, device->data, sizeof(uint64_t));
    a->have_target_device = true;
}
static void fb_tranche_formats(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb, struct wl_array *indices) {
    (void)fb; struct app *a = data;
    const uint16_t *idx = indices->data;
    size_t n = indices->size / sizeof(uint16_t);
    struct entry { uint32_t format, pad; uint64_t modifier; } *table =
        mmap(NULL, a->table_size, PROT_READ, MAP_PRIVATE, a->table_fd, 0);
    assert(table != MAP_FAILED);
    for (size_t i = 0; i < n; i++) {
        assert((size_t)idx[i] * sizeof(*table) < a->table_size);
        if (table[idx[i]].modifier != MOD_LINEAR) { printf("feedback-nonlinear format=0x%x modifier=0x%" PRIx64 "\n", table[idx[i]].format, table[idx[i]].modifier); continue; }
        a->tranche_formats++;
        if (table[idx[i]].format == FORMAT_ARGB8888) a->have_argb = true;
        if (table[idx[i]].format == FORMAT_XRGB8888) a->have_xrgb = true;
    }
    munmap(table, a->table_size);
}
static void fb_tranche_flags(void *d, struct zwp_linux_dmabuf_feedback_v1 *fb, uint32_t flags) { (void)d; (void)fb; (void)flags; }
static const struct zwp_linux_dmabuf_feedback_v1_listener fb_listener = {
    .done = fb_done, .format_table = fb_format_table, .main_device = fb_main_device, .tranche_done = fb_tranche_done,
    .tranche_target_device = fb_tranche_target_device, .tranche_formats = fb_tranche_formats, .tranche_flags = fb_tranche_flags,
};

static void created(void *data, struct zwp_linux_buffer_params_v1 *p, struct wl_buffer *b) { (void)p; (void)b; ((struct app *)data)->created++; }
static void failed(void *data, struct zwp_linux_buffer_params_v1 *p) { (void)p; ((struct app *)data)->failed++; }
static const struct zwp_linux_buffer_params_v1_listener params_listener = { .created = created, .failed = failed };

static void xdg_configure(void *data, struct xdg_surface *s, uint32_t serial) { struct app *a = data; xdg_surface_ack_configure(s, serial); a->configured = true; }
static const struct xdg_surface_listener xdg_surface_listener = { .configure = xdg_configure };
static void tl_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *s) { (void)d; (void)t; (void)w; (void)h; (void)s; }
static void tl_close(void *d, struct xdg_toplevel *t) { (void)d; (void)t; exit(0); }
static const struct xdg_toplevel_listener toplevel_listener = { .configure = tl_configure, .close = tl_close };
static void buffer_release(void *data, struct wl_buffer *b) { (void)b; ((struct app *)data)->released = true; }
static const struct wl_buffer_listener buffer_listener = { .release = buffer_release };

static void paint(struct app *a) {
    uint32_t left = a->swapped ? COLOR_B : COLOR_A, right = a->swapped ? COLOR_A : COLOR_B;
    for (int y = 0; y < H; y++) {
        uint32_t *row = (uint32_t *)(a->pixels + a->offset + (size_t)y * STRIDE);
        for (int x = 0; x < W; x++) row[x] = x < W / 2 ? left : right;
    }
}
static void commit(struct app *a) {
    wl_surface_attach(a->surface, a->buffer, 0, 0);
    wl_surface_damage_buffer(a->surface, 0, 0, W, H);
    wl_surface_commit(a->surface);
    wl_display_roundtrip(a->display);
}
/* a `create` request that has to be answered with `failed` */
static void expect_failed(struct app *a, const char *what, uint32_t format, uint64_t modifier, bool second_plane) {
    unsigned before = a->failed;
    struct zwp_linux_buffer_params_v1 *p = zwp_linux_dmabuf_v1_create_params(a->dmabuf);
    zwp_linux_buffer_params_v1_add_listener(p, &params_listener, a);
    zwp_linux_buffer_params_v1_add(p, a->fd, 0, a->offset, STRIDE, modifier >> 32, modifier & 0xffffffffu);
    if (second_plane) zwp_linux_buffer_params_v1_add(p, a->fd, 1, a->offset, STRIDE, modifier >> 32, modifier & 0xffffffffu);
    zwp_linux_buffer_params_v1_create(p, W, H, format, 0);
    wl_display_roundtrip(a->display);
    bool ok = a->failed == before + 1;
    printf("%s %s\n", ok ? "negative-ok" : "negative-FAIL", what);
    if (!ok) a->negative_failures++;
    zwp_linux_buffer_params_v1_destroy(p);
}

int main(int argc, char **argv) {
    struct app a = { .table_fd = -1, .offset = argc > 1 ? strtoul(argv[1], NULL, 0) : 0 };
#ifdef PS5WL_PS5
#ifdef PS5WL_DMABUF_FEEDBACK_ONLY
    if (ps5wl_client_init("ps5wl-feedback", 9684) < 0) return 1;
#else
    if (ps5wl_client_init("ps5wl-dmabuf", 9681) < 0) return 1;
#endif
    a.display = ps5wl_client_connect(15000);
#else
    a.display = wl_display_connect(NULL);
#endif
    if (!a.display) { fprintf(stderr, "no display\n"); return 1; }
    struct wl_registry *registry = wl_display_get_registry(a.display);
    wl_registry_add_listener(registry, &registry_listener, &a);
    wl_display_roundtrip(a.display);
    if (!a.compositor || !a.wm || !a.dmabuf) { printf("dmabuf-FAIL globals compositor=%d wm=%d dmabuf=%d\n", !!a.compositor, !!a.wm, !!a.dmabuf); return 1; }
    printf("dmabuf-global version=%u\n", zwp_linux_dmabuf_v1_get_version(a.dmabuf));

    struct zwp_linux_dmabuf_feedback_v1 *fb = zwp_linux_dmabuf_v1_get_default_feedback(a.dmabuf);
    zwp_linux_dmabuf_feedback_v1_add_listener(fb, &fb_listener, &a);
    while (!a.feedback_done) if (wl_display_roundtrip(a.display) < 0) return 1;
    printf("feedback main_device=0x%" PRIx64 " target_device=0x%" PRIx64 " linear_formats=%u argb=%d xrgb=%d\n",
           a.main_device, a.target_device, a.tranche_formats, a.have_argb, a.have_xrgb);
    if (!a.have_main_device || !a.have_target_device || a.main_device != 0xE280 || a.target_device != 0xE280 ||
        !a.have_argb || !a.have_xrgb) { printf("feedback-FAIL\n"); return 1; }

#ifdef PS5WL_DMABUF_FEEDBACK_ONLY
    /* The painted-pixels row has already passed on the console.  Isolate the
     * missing v4 feedback and negative-buffer evidence without replaying it. */
    a.size = (size_t)STRIDE * H;
    a.fd = ps5wl_client_shm(a.size);
    if (a.fd < 0) {
        printf("feedback-FAIL shared memory errno=%d\n", errno);
        ps5log_flush_wait(1500);
        return 1;
    }
    expect_failed(&a, "tiled-modifier", FORMAT_ARGB8888, MOD_I915_X_TILED, false);
    expect_failed(&a, "two-planes", FORMAT_ARGB8888, MOD_LINEAR, true);
    expect_failed(&a, "unoffered-format", FORMAT_NV12, MOD_LINEAR, false);
    printf("RESULT feedback-only failures=%u\n", a.negative_failures);
    ps5log_flush_wait(1500);
    sleep(25); /* Keep port 9684 open until the console log observer attaches. */
    return a.negative_failures ? 1 : 0;
#endif

    a.size = a.offset + (size_t)STRIDE * H;
#ifdef PS5WL_PS5
    a.fd = ps5wl_client_shm(a.size);
#else
    a.fd = memfd_create("guest-blob", MFD_CLOEXEC);
#endif
    if (a.fd < 0 || ftruncate(a.fd, (a.size + 4095) & ~(size_t)4095)) { perror("memfd"); return 1; }
    a.pixels = mmap(NULL, a.size, PROT_READ | PROT_WRITE, MAP_SHARED, a.fd, 0);
    assert(a.pixels != MAP_FAILED);
    memset(a.pixels, 0, a.size);
    paint(&a);

    a.surface = wl_compositor_create_surface(a.compositor);
    a.xdg_surface = xdg_wm_base_get_xdg_surface(a.wm, a.surface);
    xdg_surface_add_listener(a.xdg_surface, &xdg_surface_listener, &a);
    a.toplevel = xdg_surface_get_toplevel(a.xdg_surface);
    xdg_toplevel_add_listener(a.toplevel, &toplevel_listener, &a);
    xdg_toplevel_set_title(a.toplevel, "dmabuf");
    wl_surface_commit(a.surface);
    while (!a.configured) if (wl_display_roundtrip(a.display) < 0) return 1;

    struct zwp_linux_buffer_params_v1 *p = zwp_linux_dmabuf_v1_create_params(a.dmabuf);
    zwp_linux_buffer_params_v1_add(p, a.fd, 0, a.offset, STRIDE, MOD_LINEAR >> 32, MOD_LINEAR & 0xffffffffu);
    a.buffer = zwp_linux_buffer_params_v1_create_immed(p, W, H, FORMAT_ARGB8888, 0);
    zwp_linux_buffer_params_v1_destroy(p);
    wl_buffer_add_listener(a.buffer, &buffer_listener, &a);
    commit(&a);
    printf("dmabuf-committed offset=%zu stride=%d\n", a.offset, STRIDE);

    expect_failed(&a, "tiled-modifier", FORMAT_ARGB8888, MOD_I915_X_TILED, false);
    expect_failed(&a, "two-planes", FORMAT_ARGB8888, MOD_LINEAR, true);
    expect_failed(&a, "unoffered-format", FORMAT_NV12, MOD_LINEAR, false);
    printf("dmabuf-ready\n");
    fflush(stdout);

#ifdef PS5WL_PS5
    /* Keep the painted buffer visible while the console runner captures VideoOut. */
    sleep(15);
#else
    char line[64];
    while (fgets(line, sizeof(line), stdin)) {
        if (!strncmp(line, "swap", 4)) {
            a.swapped = !a.swapped;
            paint(&a);
            commit(&a);
            printf("dmabuf-swapped %d\n", a.swapped);
            fflush(stdout);
        } else if (!strncmp(line, "quit", 4)) break;
    }
#endif
    printf("dmabuf-exit\n");
#ifdef PS5WL_PS5
    ps5log_flush_wait(1500);
#endif
    return a.negative_failures ? 1 : 0;
}
