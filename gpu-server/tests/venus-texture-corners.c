/* Native pinned-vrend regression for a fullscreen Venus HOST3D SHM import.
 * Build the host renderer with virgl_gl=true first. Example (from ps5_wayland):
 *   PKG_CONFIG_PATH=build/gpud/host/install/lib/pkgconfig cc -std=gnu11 -O2 \
 *     -Ibuild/gpud/sources/virglrenderer-1.2.0/src -Ibuild/gpud/host \
 *     gpu-server/tests/venus-texture-corners.c -o build/gpud/venus-texture-corners \
 *     $(PKG_CONFIG_PATH=build/gpud/host/install/lib/pkgconfig pkg-config --cflags --libs --static ps5wl-gpud)
 *   EGL_PLATFORM=surfaceless LIBGL_ALWAYS_SOFTWARE=1 build/gpud/venus-texture-corners
 * Expected: VENUS_TEXTURE_CORNERS PASS frames=2 size=1920x1008 stride=8192
 * Fails on an incorrect unpack pitch, incomplete lower-right upload, lost
 * alpha, or a source texture that is not refreshed on the second submit.
 */
#define _GNU_SOURCE
#include <epoxy/gl.h>
#include <EGL/egl.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "virglrenderer.h"
#include "virgl_hw.h"
#include "virgl_protocol.h"

#define PIPE_TEXTURE_2D 2u
#define WIDTH 1920u
#define HEIGHT 1008u
#define STRIDE 8192u  /* 7680 bytes of pixels, 512 bytes of row padding. */
#define OFFSET 256u
#define PAGE 16384u
#define SOURCE 42u
#define TARGET 43u
#define CTX 1u
#define BIND (VIRGL_BIND_SAMPLER_VIEW | VIRGL_BIND_RENDER_TARGET)

static void fence_done(void *cookie, uint32_t id)
{
    (void)cookie;
    (void)id;
}

/* Four identifiable corner blocks and the reported lower-right hole;
 * all other pixels vary with both coordinates and frame number. */
static void pixel(unsigned frame, unsigned x, unsigned y, unsigned char out[4])
{
    if (x < 32 && y < 32) {
        out[0] = 0x21; out[1] = 0x32; out[2] = 0xd3;
    } else if (x >= WIDTH - 32 && y < 32) {
        out[0] = 0x54; out[1] = 0xd5; out[2] = 0x46;
    } else if (x < 32 && y >= HEIGHT - 32) {
        out[0] = 0xe7; out[1] = 0x68; out[2] = 0x79;
    } else if (x >= WIDTH - 32 && y >= HEIGHT - 32) {
        out[0] = 0x8a; out[1] = 0x9b; out[2] = 0xec;
    } else if (x >= 1550 && x < 1885 && y >= 827) {
        out[0] = (unsigned char)(0x11 + (x & 31));
        out[1] = (unsigned char)(0x90 + (y & 31));
        out[2] = 0xe3;
    } else {
        out[0] = (unsigned char)(x * 13u + y * 3u + 29u);
        out[1] = (unsigned char)(x * 7u + y * 17u + 47u);
        out[2] = (unsigned char)(x * 19u + y * 11u + 61u);
    }
    if (frame == 2) {
        out[0] ^= 0x5a;
        out[1] ^= 0xc3;
        out[2] ^= 0x96;
    }
    out[3] = 0xff;
}

static void write_frame(unsigned char *shm, unsigned frame)
{
    for (unsigned y = 0; y < HEIGHT; ++y) {
        unsigned char *row = shm + OFFSET + (size_t)y * STRIDE;
        for (unsigned x = 0; x < WIDTH; ++x)
            pixel(frame, x, y, row + (size_t)x * 4);
        if (y + 1 < HEIGHT)
            memset(row + WIDTH * 4, 0x37 ^ frame, STRIDE - WIDTH * 4);
    }
}

static int submit(const uint32_t *command, size_t words, const char *label)
{
    int ret = virgl_renderer_submit_cmd((void *)command, CTX, (int)words);
    if (ret) {
        fprintf(stderr, "FAIL %s submit: %d\n", label, ret);
        return -1;
    }
    return 0;
}

static int check_texture(GLuint tex, unsigned frame, const char *label,
                         unsigned char *readback)
{
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_BGRA, GL_UNSIGNED_BYTE, readback);
    GLenum err = glGetError();
    if (err) {
        fprintf(stderr, "FAIL frame=%u %s glGetTexImage error=0x%x\n", frame, label, err);
        return -1;
    }
    size_t errors = 0, corner_errors = 0, hole_errors = 0, alpha_errors = 0;
    for (unsigned y = 0; y < HEIGHT; ++y) {
        for (unsigned x = 0; x < WIDTH; ++x) {
            unsigned char expected[4];
            pixel(frame, x, y, expected);
            const unsigned char *got = readback + ((size_t)y * WIDTH + x) * 4;
            if (memcmp(got, expected, 4)) {
                if (errors < 8)
                    fprintf(stderr, "FAIL frame=%u %s (%u,%u) BGRA=%02x%02x%02x%02x expected=%02x%02x%02x%02x\n",
                            frame, label, x, y, got[0], got[1], got[2], got[3],
                            expected[0], expected[1], expected[2], expected[3]);
                ++errors;
                if ((x < 32 || x >= WIDTH - 32) && (y < 32 || y >= HEIGHT - 32))
                    ++corner_errors;
                if (x >= 1550 && x < 1885 && y >= 827)
                    ++hole_errors;
                if (got[3] != 0xff)
                    ++alpha_errors;
            }
        }
    }
    printf("frame=%u %s mismatches=%zu corner=%zu lower_right=%zu alpha=%zu\n",
           frame, label, errors, corner_errors, hole_errors, alpha_errors);
    return errors ? -1 : 0;
}

int main(void)
{
    const size_t span = (size_t)(HEIGHT - 1) * STRIDE + WIDTH * 4;
    const size_t size = (OFFSET + span + PAGE - 1) & ~(size_t)(PAGE - 1);
    unsigned char *shm = MAP_FAILED, *readback = NULL;
    int fd = -1, initialized = 0, context = 0, source = 0, target = 0, status = 1;
    struct virgl_renderer_callbacks callbacks = { .version = 1, .write_fence = fence_done };
    struct virgl_renderer_resource_import_blob_args blob = {
        .res_handle = SOURCE, .blob_mem = VIRGL_RENDERER_BLOB_MEM_HOST3D,
        .fd_type = VIRGL_RENDERER_BLOB_FD_TYPE_SHM, .size = size,
    };
    struct virgl_renderer_resource_create_args dst = {
        .handle = TARGET, .target = PIPE_TEXTURE_2D,
        .format = VIRGL_FORMAT_B8G8R8A8_UNORM, .bind = BIND,
        .width = WIDTH, .height = HEIGHT, .depth = 1, .array_size = 1,
    };
    struct virgl_renderer_resource_info src_info = {0}, dst_info = {0};
    const uint32_t set_type[] = {
        VIRGL_CMD0(VIRGL_CCMD_PIPE_RESOURCE_SET_TYPE, 0, VIRGL_PIPE_RES_SET_TYPE_SIZE(1)),
        SOURCE, VIRGL_FORMAT_B8G8R8A8_UNORM, BIND, WIDTH, HEIGHT, 0, 0, 0,
        STRIDE, OFFSET,
    };
    const uint32_t copy[] = {
        VIRGL_CMD0(VIRGL_CCMD_RESOURCE_COPY_REGION, 0, VIRGL_CMD_RESOURCE_COPY_REGION_SIZE),
        TARGET, 0, 0, 0, 0, SOURCE, 0, 0, 0, 0, WIDTH, HEIGHT, 1,
    };
    if (size % PAGE || size <= OFFSET + span || size != (size_t)((OFFSET + span + PAGE - 1) / PAGE) * PAGE) {
        fprintf(stderr, "FAIL invalid 16KiB-rounded SHM sizing\n");
        return 1;
    }
    fd = memfd_create("venus-texture-corners", 0);
    if (fd < 0 || ftruncate(fd, (off_t)size)) {
        perror("memfd_create/ftruncate");
        goto out;
    }
    shm = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    readback = malloc((size_t)WIDTH * HEIGHT * 4);
    if (shm == MAP_FAILED || !readback) {
        perror("mmap/malloc");
        goto out;
    }
    write_frame(shm, 1);
    int ret = virgl_renderer_init(&initialized, VIRGL_RENDERER_USE_EGL |
                                  VIRGL_RENDERER_USE_SURFACELESS, &callbacks);
    if (ret) { fprintf(stderr, "FAIL renderer init: %d\n", ret); goto out; }
    initialized = 1;
    ret = virgl_renderer_context_create_with_flags(CTX, 2, 7, "corners");
    if (ret) { fprintf(stderr, "FAIL virgl context: %d\n", ret); goto out; }
    context = 1;
    /* The import takes ownership of this duplicate, not the writer's FD. */
    blob.fd = dup(fd);
    if (blob.fd < 0) { perror("dup"); goto out; }
    ret = virgl_renderer_resource_import_blob(&blob);
    if (ret) { fprintf(stderr, "FAIL SHM import: %d\n", ret); goto out; }
    source = 1;
    virgl_renderer_ctx_attach_resource(CTX, SOURCE);
    if (submit(set_type, sizeof(set_type) / sizeof(*set_type), "SET_TYPE")) goto out;
    ret = virgl_renderer_resource_create(&dst, NULL, 0);
    if (ret) { fprintf(stderr, "FAIL mirror create: %d\n", ret); goto out; }
    target = 1;
    virgl_renderer_ctx_attach_resource(CTX, TARGET);
    virgl_renderer_resource_get_info(SOURCE, &src_info);
    virgl_renderer_resource_get_info(TARGET, &dst_info);
    if (!src_info.tex_id || !dst_info.tex_id ||
        !glIsTexture(src_info.tex_id) || !glIsTexture(dst_info.tex_id) ||
        src_info.width != WIDTH || src_info.height != HEIGHT ||
        dst_info.width != WIDTH || dst_info.height != HEIGHT) {
        fprintf(stderr, "FAIL materialization src tex=%u %ux%u dst tex=%u %ux%u\n",
                src_info.tex_id, src_info.width, src_info.height,
                dst_info.tex_id, dst_info.width, dst_info.height);
        goto out;
    }
    /* A fresh command submit must refresh the import before copying it. */
    int bad = 0;
    for (unsigned frame = 1; frame <= 2; ++frame) {
        if (frame == 2)
            write_frame(shm, frame);
        if (submit(copy, sizeof(copy) / sizeof(*copy), "COPY_REGION")) goto out;
        int src_bad = check_texture(src_info.tex_id, frame, "source", readback);
        int dst_bad = check_texture(dst_info.tex_id, frame, "mirror", readback);
        bad |= src_bad || dst_bad;
    }
    if (bad) goto out;
    printf("VENUS_TEXTURE_CORNERS PASS frames=2 size=%ux%u stride=%u\n", WIDTH, HEIGHT, STRIDE);
    status = 0;
out:
    if (context && source) virgl_renderer_ctx_detach_resource(CTX, SOURCE);
    if (context && target) virgl_renderer_ctx_detach_resource(CTX, TARGET);
    if (source) virgl_renderer_resource_unref(SOURCE);
    if (target) virgl_renderer_resource_unref(TARGET);
    if (context) virgl_renderer_context_destroy(CTX);
    if (initialized) virgl_renderer_cleanup(&initialized);
    if (shm != MAP_FAILED) munmap(shm, size);
    if (fd >= 0) close(fd);
    free(readback);
    return status;
}
