/* A file as guest RAM behind gpud's PS5 mapping backend, and vrend on it in this process (tests/venus-alias-pages.c, tests/zink-export-pages.c). */
#ifndef GUEST_PAGES_GL_H
#define GUEST_PAGES_GL_H
#include "gpud_guest.h"
#include "ps5wl_gpud.h"
#include "virgl_hw.h"
#include "virgl_protocol.h"
#include "virglrenderer.h"

#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

#define MIB (UINT64_C(1) << 20)
static int guest_fd;

static int ram_reserve(void *opaque, uint64_t bytes, uint64_t alignment, void **va)
{
    (void)opaque;
    uint8_t *raw = mmap(NULL, bytes + alignment, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) return -ENOMEM;
    uint8_t *base = (uint8_t *)(((uintptr_t)raw + alignment - 1) & ~(uintptr_t)(alignment - 1));
    if (base > raw) munmap(raw, (size_t)(base - raw));
    munmap(base + bytes, (size_t)(raw + alignment - base));
    *va = base;
    return 0;
}

static int ram_map(void *opaque, void *va, uint64_t offset, uint64_t bytes)
{
    (void)opaque;
    return mmap(va, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, guest_fd, (off_t)offset) == va ? 0 : -ENOMEM;
}

static int ram_unmap(void *opaque, void *va, uint64_t bytes, bool keep)
{
    (void)opaque;
    if (!keep) return munmap(va, bytes) ? -EIO : 0;
    return mmap(va, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == va ? 0 : -EIO;
}

static int ram_room(void *opaque, uint64_t bytes) { (void)opaque; (void)bytes; return 1; }

static void write_fence(void *cookie, uint32_t fence) { (void)cookie; (void)fence; }
static uint64_t gl_done;
static void write_context_fence(void *cookie, uint32_t ctx, uint32_t ring, uint64_t fence)
{
    (void)cookie; (void)ctx; (void)ring;
    __atomic_store_n(&gl_done, fence, __ATOMIC_RELEASE);
}

/* guest RAM, its pool chunks from 256 MiB, the limits; then vrend.  false: no OpenGL on this machine */
static bool guest_pages_gl_start(void)
{
    char path[] = "guest-pages-glXXXXXX";
    guest_fd = mkstemp(path);
    assert(guest_fd >= 0 && !ftruncate(guest_fd, (off_t)(512 * MIB)));
    unlink(path);
    static const struct ps5wl_gpud_guest_ops ops = {.reserve = ram_reserve, .map = ram_map, .unmap = ram_unmap, .room = ram_room};
    assert(ps5wl_gpud_guest_enable(&ops, NULL) == 0);
    for (uint32_t i = 0; i < 128; i++) {
        const struct gpud_guest_run chunk = {256 * MIB + i * GPUD_GUEST_CHUNK, GPUD_GUEST_CHUNK};
        assert(gpud_guest_pool_give(i, &chunk, 1) == 0);
    }
    gpud_guest_set_limits(UINT64_C(1) << 30, UINT64_C(512) << 20);
    /* on the console Mesa is linked with the server: its entry points are found by name */
    if (!dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL)) return false;
    static struct virgl_renderer_callbacks callbacks = {.version = VIRGL_RENDERER_CALLBACKS_VERSION, .write_fence = write_fence,
                                                        .write_context_fence = write_context_fence};
    return virgl_renderer_init(&callbacks, VIRGL_RENDERER_USE_EGL | VIRGL_RENDERER_USE_SURFACELESS | VIRGL_RENDERER_THREAD_SYNC, &callbacks) == 0;
}

#define GL_CTX 7u
#define GL_WORDS 1024u
static uint32_t gl_words[GL_WORDS], gl_n;
static void gl_cmd(uint32_t op, uint32_t object, const uint32_t *body, uint32_t n)
{
    assert(gl_n + n < GL_WORDS);
    gl_words[gl_n++] = VIRGL_CMD0(op, object, n);
    memcpy(gl_words + gl_n, body, n * 4);
    gl_n += n;
}
#define GL_CMD(op, object, ...) do { const uint32_t body[] = {__VA_ARGS__}; gl_cmd(op, object, body, sizeof(body) / 4); } while (0)

static uint32_t f32(float value)
{
    uint32_t word;
    memcpy(&word, &value, 4);
    return word;
}

/* the commands run, and the GPU is done with them */
static void gl_run(void)
{
    static uint64_t fence;
    assert(virgl_renderer_submit_cmd(gl_words, GL_CTX, (int)gl_n) == 0);
    gl_n = 0;
    assert(virgl_renderer_context_create_fence(GL_CTX, 0, 0, ++fence) == 0);
    for (unsigned i = 0; __atomic_load_n(&gl_done, __ATOMIC_ACQUIRE) != fence; i++) {
        assert(i < 20000);
        virgl_renderer_poll();
        usleep(500);
    }
}

static void gl_resource(uint32_t id, uint32_t target, uint32_t format, uint32_t bind, uint32_t width, uint32_t height)
{
    struct virgl_renderer_resource_create_args args = {.handle = id, .target = target, .format = format, .bind = bind,
                                                       .width = width, .height = height, .depth = 1, .array_size = 1};
    assert(virgl_renderer_resource_create(&args, NULL, 0) == 0);
    virgl_renderer_ctx_attach_resource(GL_CTX, (int)id);
}

static void gl_drop(uint32_t id)
{
    virgl_renderer_ctx_detach_resource(GL_CTX, (int)id);
    virgl_renderer_resource_unref(id);
}

static void gl_transfer(uint32_t id, uint32_t width, uint32_t height, uint32_t *pixels, bool write)
{
    struct virgl_box box = {.w = width, .h = height, .d = 1};
    struct iovec iov = {pixels, (size_t)width * height * 4};
    assert((write ? virgl_renderer_transfer_write_iov(id, GL_CTX, 0, (int)width * 4, 0, &box, 0, &iov, 1)
                  : virgl_renderer_transfer_read_iov(id, GL_CTX, 0, width * 4, 0, &box, 0, &iov, 1)) == 0);
}
#endif
