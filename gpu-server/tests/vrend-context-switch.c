/* Native virglrenderer regression: creating a second guest context must not
 * invalidate the first context's VAOs; the first context must also be able to
 * sample and render into every stock dumb-2D scanout format with PS5's exact
 * SCANOUT|SHARED|SAMPLER_VIEW|RENDER_TARGET bind mask.
 */
#include <epoxy/gl.h>
#include <EGL/egl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#ifndef PS5WL_GPUD
#define PS5WL_GPUD 1
#endif
#include "virglrenderer.h"
#include "virgl_hw.h"
#include "virgl_protocol.h"
/* Gallium's pipe_texture_target ABI; the public virgl header omits it. */
#define PIPE_TEXTURE_2D 2u

static unsigned fences;

static void fence_done(void *cookie, uint32_t id)
{
    (void)cookie;
    (void)id;
    fences++;
}

static int coherent_buffer_storage(void)
{
    union virgl_caps caps = {0};
    virgl_renderer_fill_caps(2, 0, &caps);
    if (!(caps.v2.capability_bits & VIRGL_CAP_ARB_BUFFER_STORAGE)) {
        fprintf(stderr, "host vrend does not advertise coherent buffer storage\n");
        return 1;
    }

    GLuint buffers[2];
    glGenBuffers(2, buffers);
    glBindBuffer(GL_COPY_READ_BUFFER, buffers[0]);
    glBufferStorage(GL_COPY_READ_BUFFER, 64, NULL,
                    GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT);
    uint32_t *mapped = glMapBufferRange(GL_COPY_READ_BUFFER, 0, 64,
                                       GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT |
                                       GL_MAP_COHERENT_BIT);
    if (!mapped || glGetError() != GL_NO_ERROR) {
        fprintf(stderr, "persistent coherent buffer map failed\n");
        return 1;
    }
    uint32_t expected[16];
    for (unsigned i = 0; i < 16; i++)
        mapped[i] = expected[i] = 0x31415926u + i;

    glBindBuffer(GL_COPY_WRITE_BUFFER, buffers[1]);
    glBufferData(GL_COPY_WRITE_BUFFER, 64, NULL, GL_STATIC_DRAW);
    glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, 64);
    glFinish();
    uint32_t copied[16];
    glGetBufferSubData(GL_COPY_WRITE_BUFFER, 0, sizeof(copied), copied);
    bool ok = glGetError() == GL_NO_ERROR &&
              memcmp(copied, expected, sizeof(copied)) == 0;
    glBindBuffer(GL_COPY_READ_BUFFER, buffers[0]);
    glUnmapBuffer(GL_COPY_READ_BUFFER);
    glDeleteBuffers(2, buffers);
    if (!ok)
        fprintf(stderr, "coherent mapped CPU writes did not reach the GPU copy\n");
    return ok ? 0 : 1;
}

static unsigned backing_releases;

static void release_backing(void *ptr, uint64_t size)
{
    if (munmap(ptr, size) == 0)
        backing_releases++;
}

static int shared_pinned_buffer_lifetime(void)
{
    if (!epoxy_has_gl_extension("GL_AMD_pinned_memory")) {
        puts("SKIP: pinned backing lifetime requires GL_AMD_pinned_memory");
        return 0;
    }
    const size_t span = 16384;
    const uint32_t id = 19;
    struct virgl_renderer_resource_create_args args = {
        .handle = id, .target = 0, .format = VIRGL_FORMAT_R8_UNORM,
        .bind = VIRGL_BIND_INDEX_BUFFER, .width = 64,
        .height = 1, .depth = 1, .array_size = 1,
        .flags = VIRGL_RESOURCE_FLAG_MAP_PERSISTENT | VIRGL_RESOURCE_FLAG_MAP_COHERENT,
    };
    if (virgl_renderer_resource_create(&args, NULL, 0))
        return 1;
    void *backing = mmap(NULL, span, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (backing == MAP_FAILED)
        return 1;
    if (virgl_renderer_resource_pin(id, backing, span, release_backing)) {
        munmap(backing, span);
        return 1;
    }
    virgl_renderer_ctx_attach_resource(1, id);
    virgl_renderer_ctx_attach_resource(2, id);
    uint32_t bind[] = {VIRGL_CMD0(VIRGL_CCMD_SET_INDEX_BUFFER, 0, 3), id, 2, 0};
    if (virgl_renderer_submit_cmd(bind, 2, 4))
        return 1;
    virgl_renderer_ctx_detach_resource(1, id);
    virgl_renderer_resource_unref(id);
    /* Context 2 has lost the handle but retains the index-buffer binding. */
    if (backing_releases != 0) {
        fprintf(stderr, "pinned backing released before its shared binding\n");
        return 1;
    }
    uint32_t unbind[] = {VIRGL_CMD0(VIRGL_CCMD_SET_INDEX_BUFFER, 0, 1), 0};
    if (virgl_renderer_submit_cmd(unbind, 2, 2) || backing_releases != 1) {
        fprintf(stderr, "pinned backing not released exactly once after unbind\n");
        return 1;
    }
    puts("PASS: shared pinned buffer backing outlives its public handle");
    return 0;
}

static int shared_texture_helper(void)
{
    const uint32_t id = 91;
    uint8_t expected[] = {0, 255, 0, 255, 255, 0, 0, 255,
                          0, 0, 255, 255, 255, 255, 0, 255};
    struct virgl_renderer_resource_create_args args = {
        .handle = id, .target = PIPE_TEXTURE_2D,
        .format = VIRGL_FORMAT_R8G8B8A8_UNORM,
        .bind = VIRGL_BIND_SHARED | VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW,
        .width = 2, .height = 2, .depth = 1, .array_size = 1,
    };
    if (virgl_renderer_resource_create(&args, NULL, 0))
        return 1;
    virgl_renderer_ctx_attach_resource(1, id);
    virgl_renderer_ctx_attach_resource(2, id);
    struct virgl_renderer_resource_info info = {0};
    virgl_renderer_resource_get_info(id, &info);
    glBindTexture(GL_TEXTURE_2D, info.tex_id);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, expected);
    glFinish();
    bool ok = info.tex_id && glGetError() == GL_NO_ERROR;
    EGLContext producer = eglGetCurrentContext();
    EGLDisplay display = eglGetCurrentDisplay();
    if (!eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT))
        return 1;

    virgl_renderer_gl_context helper = virgl_renderer_gl_helper_begin();
    if (helper) {
        uint8_t copied[sizeof(expected)] = {0};
        ok &= eglGetCurrentContext() != producer && glIsTexture(info.tex_id);
        glBindTexture(GL_TEXTURE_2D, info.tex_id);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, copied);
        ok &= glGetError() == GL_NO_ERROR && memcmp(copied, expected, sizeof(copied)) == 0;
        virgl_renderer_gl_helper_end(helper);
    } else {
        ok = false;
    }
    uint32_t nop = 0;
    if (virgl_renderer_submit_cmd(&nop, 1, 1))
        return 1;
    virgl_renderer_ctx_detach_resource(1, id);
    virgl_renderer_ctx_detach_resource(2, id);
    virgl_renderer_resource_unref(id);
    if (!ok) {
        fprintf(stderr, "GL export helper did not see exact shared texture bytes\n");
        return 1;
    }
    puts("PASS: export helper reads exact texture bytes attached to two guest contexts");
    return 0;
}

int main(void)
{
    struct virgl_renderer_callbacks cb = { .version = 1, .write_fence = fence_done };
    uint32_t nop = 0; /* VIRGL_CCMD_NOP with zero payload. */
    GLuint vaos[6] = {0};
    static const uint32_t scanout_formats[] = {
        VIRGL_FORMAT_B8G8R8A8_UNORM, VIRGL_FORMAT_B8G8R8X8_UNORM,
        VIRGL_FORMAT_A8R8G8B8_UNORM, VIRGL_FORMAT_X8R8G8B8_UNORM,
        VIRGL_FORMAT_R8G8B8A8_UNORM, VIRGL_FORMAT_R8G8B8X8_UNORM,
    };
    const uint32_t scanout_bind = VIRGL_BIND_SCANOUT | VIRGL_BIND_SHARED |
                                  VIRGL_BIND_SAMPLER_VIEW | VIRGL_BIND_RENDER_TARGET;
    GLuint fbo;
    EGLContext first, after_create, after_switch;
    int ret;

    ret = virgl_renderer_init(&fences, VIRGL_RENDERER_USE_EGL |
                            VIRGL_RENDERER_USE_SURFACELESS, &cb);
    if (ret) { fprintf(stderr, "renderer init: %d\n", ret); return 1; }
    ret = virgl_renderer_context_create_with_flags(1, 2, 5, "first");
    if (ret) { fprintf(stderr, "context1 create: %d\n", ret); return 1; }
    ret = virgl_renderer_submit_cmd(&nop, 1, 1);
    if (ret) { fprintf(stderr, "context1 NOP: %d\n", ret); return 1; }
    first = eglGetCurrentContext();
    glGenVertexArrays(6, vaos);
    glBindVertexArray(vaos[5]);
    if (!glIsVertexArray(vaos[5]) || glGetError() != GL_NO_ERROR) {
        fprintf(stderr, "initial VAO creation failed\n"); return 1;
    }
    glGenFramebuffers(1, &fbo);
    for (unsigned i = 0; i < sizeof(scanout_formats) / sizeof(scanout_formats[0]); i++) {
        uint32_t id = 2 + i;
        struct virgl_renderer_resource_create_args args = {
            .handle = id, .target = PIPE_TEXTURE_2D, .format = scanout_formats[i],
            .bind = scanout_bind, .width = 16, .height = 16, .depth = 1,
            .array_size = 1, .flags = VIRGL_RESOURCE_Y_0_TOP,
        };
        struct virgl_renderer_resource_info info = {0};
        ret = virgl_renderer_resource_create(&args, NULL, 0);
        if (ret) {
            fprintf(stderr, "2D mirror format %u create: %d\n", args.format, ret);
            return 3;
        }
        virgl_renderer_ctx_attach_resource(1, id);
        ret = virgl_renderer_resource_get_info(id, &info);
        /* No-GBM winsys returns -1 for absent DRM export attributes even
         * after populating tex_id. Test the GL object, not fd exportability. */
        if (!info.tex_id || !glIsTexture(info.tex_id)) {
            fprintf(stderr, "2D mirror format %u has no GL texture (%d, %u)\n",
                    args.format, ret, info.tex_id);
            return 3;
        }
        const uint32_t sampler[] = {
            VIRGL_CMD0(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SAMPLER_VIEW,
                       VIRGL_OBJ_SAMPLER_VIEW_SIZE),
            100 + i, id, args.format | (PIPE_TEXTURE_2D << 24), 0, 0, 0,
        };
        ret = virgl_renderer_submit_cmd((void *)sampler, 1, sizeof(sampler) / sizeof(sampler[0]));
        if (ret) {
            fprintf(stderr, "2D mirror format %u sampler view: %d\n", args.format, ret);
            return 3;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, info.tex_id, 0);
        GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        GLenum error = glGetError();
        if (status != GL_FRAMEBUFFER_COMPLETE || error != GL_NO_ERROR) {
            fprintf(stderr, "2D mirror format %u FBO incomplete: 0x%x GL: 0x%x\n",
                    args.format, status, error);
            return 3;
        }
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, 0, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        virgl_renderer_ctx_detach_resource(1, id);
        virgl_renderer_resource_unref(id);
    }
    glDeleteFramebuffers(1, &fbo);
    if (coherent_buffer_storage()) return 4;
    ret = virgl_renderer_context_create_with_flags(2, 2, 6, "second");
    if (ret) { fprintf(stderr, "context2 create: %d\n", ret); return 1; }
    after_create = eglGetCurrentContext();
    ret = virgl_renderer_submit_cmd(&nop, 1, 1);
    after_switch = eglGetCurrentContext();
    if (ret) { fprintf(stderr, "context1 resume NOP: %d\n", ret); return 1; }
    glBindVertexArray(vaos[5]);
    GLenum gl_error = glGetError();
    printf("ctx1=%p ctx_after_create2=%p ctx_after_resume1=%p vao=%u gl_error=0x%x\n",
           (void *)first, (void *)after_create, (void *)after_switch,
           vaos[5], gl_error);
    if (shared_pinned_buffer_lifetime()) return 5;
    if (shared_texture_helper()) return 6;
    virgl_renderer_context_destroy(2);
    virgl_renderer_context_destroy(1);
    virgl_renderer_cleanup(&fences);
    if (first != after_switch || gl_error != GL_NO_ERROR) {
        fprintf(stderr, "FAIL: vrend cached context differs from current GL context\n");
        return 2;
    }
    puts("PASS: context1 VAO valid after creating context2 and resuming context1");
    return 0;
}
