/* Native reproduction of the PS5 gpud scanout export decision (Mesa/Zink/vrend
 * logic only): the same pinned, patched Mesa (patch 0014) built for the host
 * with Zink over lavapipe, driven exactly like vrend drives it:
 *   hint set -> glTexStorage2D(GL_RGBA8) -> FBO clear -> glFinish ->
 *   MesaGLInteropEGLExportObject with the private payload.
 * The direct pool is faked by an aligned host allocation; everything that
 * decides an export (hint reaching Zink, image shape, usage/flags, layout,
 * descriptor, release) is the production code.
 *
 *   cc ... zink-scanout-export-host.c -o zink-export-host -ldl -lEGL -lGL -Wl,--export-dynamic
 *   LD_LIBRARY_PATH=<host-zink>/lib:<shim dir> ./zink-export-host
 * The Vulkan loader shim (libvulkan.so.1) is built from the same file with
 * -DBUILD_LOADER_SHIM. */
#define _GNU_SOURCE
#define GL_GLEXT_PROTOTYPES 1
#ifdef BUILD_LOADER_SHIM
#include <dlfcn.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
const char *getenv_icd(void);
typedef void (*Fn)(void);
typedef Fn (*Gipa)(void *, const char *);
static Gipa icd_gipa;
static void *last_instance;
static void load(void) {
    if (icd_gipa) return;
    void *lib = dlopen(getenv_icd(), RTLD_NOW | RTLD_LOCAL);
    if (lib) icd_gipa = (Gipa)dlsym(lib, "vk_icdGetInstanceProcAddr");
}
#endif
#ifndef BUILD_LOADER_SHIM
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/mesa_glinterop.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ps5wl_venus_direct.h"
#include "zc_desc.h" /* the compositor's own descriptor validation */

#define W 1920u
#define H 1080u
static atomic_bool wanted;
static unsigned live_slices;

/* The exports Zink resolves by dlsym from the executable (same names as gpud). */
int ps5wl_scanout_wanted(void) { return atomic_load(&wanted); }
int ps5wl_venus_ready(void) { return 1; }
int ps5wl_venus_alloc(size_t bytes, size_t alignment, struct ps5wl_venus_allocation *out) {
    void *p = NULL;
    size_t span = (bytes + 0x3fff) & ~(size_t)0x3fff;
    if (alignment < 0x4000) alignment = 0x4000;
    if (posix_memalign(&p, alignment, span)) return -ENOMEM;
    memset(p, 0xa5, span);
    out->address = p;
    out->span = span;
    out->physical = (uint64_t)(uintptr_t)p;
    live_slices++;
    return 0;
}
void ps5wl_venus_free(struct ps5wl_venus_allocation *a) {
    free(a->address);
    a->address = NULL;
    live_slices--;
}

struct export_payload { uint32_t words[23]; void *ticket; };
static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAIL: " __VA_ARGS__); } else printf("ok:   " __VA_ARGS__); printf("\n"); } while (0)

static EGLDisplay g_dpy; static EGLContext g_ctx;
static int export_texture(EGLDisplay dpy, EGLContext ctx, GLuint tex, struct export_payload *p, int *written);
static GLuint make_texture(bool scanout, GLenum internal) {
    GLuint tex = 0;
    atomic_store(&wanted, scanout);
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, internal, W, H);
    if (scanout) {
        /* gpud's virgl_scanout_prepare: Zink creates the VkImage lazily, so the
         * interop lookup finalizes the texture while the hint is set; the
         * ticket is dropped at once, the texture keeps the image. */
        struct export_payload q;
        int w;
        int rc = export_texture(g_dpy, g_ctx, tex, &q, &w);
        void (*release)(void *) = dlsym(RTLD_DEFAULT, "ps5wl_mesa_scanout_release");
        if (q.ticket && release) release(q.ticket);
        printf("prepare: rc=%d written=%d ticket=%p slices=%u\n", rc, w, q.ticket, live_slices);
    }
    atomic_store(&wanted, false); printf("tex storage done tex=%u\n", tex);
    glBindTexture(GL_TEXTURE_2D, 0);
    return tex;
}
static void clear_texture(GLuint tex, float r, float g, float b) {
    GLuint fbo = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glClearColor(r, g, b, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
}
static int export_texture(EGLDisplay dpy, EGLContext ctx, GLuint tex, struct export_payload *p, int *written) {
    struct mesa_glinterop_export_in in = {.version = MESA_GLINTEROP_EXPORT_IN_VERSION,
        .target = GL_TEXTURE_2D, .obj = tex, .access = MESA_GLINTEROP_ACCESS_READ_ONLY,
        .out_driver_data_size = sizeof(*p), .out_driver_data = p};
    struct mesa_glinterop_export_out out = {.version = MESA_GLINTEROP_EXPORT_OUT_VERSION};
    memset(p, 0, sizeof(*p));
    int rc = MesaGLInteropEGLExportObject(dpy, ctx, &in, &out);
    *written = (int)out.out_driver_data_written;
    return rc;
}
static void dump(const char *what, int rc, int written, const struct export_payload *p) {
    printf("%s: interop_rc=%d written=%d ticket=%p\n", what, rc, written, p->ticket);
    for (int i = 0; i < 23; i++) printf(" w[%d]=%#x", i, p->words[i]);
    printf("\n");
}


/* Texture-from-pixmap: one context renders a resource, ANOTHER context (kwin) samples it.  Zink replaces a
 * resource's backing object the first time a context uses it for a bind its image was not created with (storage
 * image: add_resource_bind) and rebinds only the context that did it; a sampler of another context keeps reading
 * the old object.  Returns the sampled pixel of ctx2 (RGBA8) after ctx1's storage write. */
static uint32_t sample_pixel(void) {
    uint32_t px = 0;
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &px);
    return px;
}
static void cross_context_sampling(EGLDisplay dpy, EGLContext ctx1) {
    const EGLint attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 3,
                            EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
    EGLContext ctx2 = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, ctx1, attrs);
    CHECK(ctx2 != EGL_NO_CONTEXT, "second GL context sharing the first (kwin's) created");
    if (ctx2 == EGL_NO_CONTEXT) return;
    GLuint t = 0, o = 0, fbo = 0, vao = 0, pr = 0, cpr = 0;
    const unsigned N = 64;
    /* ctx1 (the X server's / the app's): the window pixmap, rendered red */
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx1);
    atomic_store(&wanted, false);
    glGenTextures(1, &t); glBindTexture(GL_TEXTURE_2D, t); glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, N, N);
    clear_texture(t, 1, 0, 0);
    glFinish();
    /* ctx2 (kwin): samples it into its own target */
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx2);
    {
        const char *vs = "#version 430\nvoid main(){ vec2 p = vec2((gl_VertexID<<1)&2, gl_VertexID&2); gl_Position = vec4(p*2.0-1.0, 0, 1); }\n";
        const char *fs = "#version 430\nlayout(binding=0) uniform sampler2D t;\nout vec4 o;\nvoid main(){ o = texelFetch(t, ivec2(gl_FragCoord.xy), 0); }\n";
        GLuint v = glCreateShader(GL_VERTEX_SHADER), f = glCreateShader(GL_FRAGMENT_SHADER);
        pr = glCreateProgram();
        glShaderSource(v, 1, &vs, NULL); glCompileShader(v); glShaderSource(f, 1, &fs, NULL); glCompileShader(f);
        glAttachShader(pr, v); glAttachShader(pr, f); glLinkProgram(pr);
    }
    glGenTextures(1, &o); glBindTexture(GL_TEXTURE_2D, o); glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, N, N);
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, o, 0);
    glGenVertexArrays(1, &vao); glBindVertexArray(vao);
    glUseProgram(pr); glViewport(0, 0, N, N);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, t);
    glDrawArrays(GL_TRIANGLES, 0, 3); glFinish();
    uint32_t first = sample_pixel();
    CHECK(first == 0xff0000ffu, "ctx2 samples ctx1's red texture (%#x)", first);
    /* ctx1: the guest writes the resource through a storage image (green): Zink replaces its backing object */
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx1);
    {
        const char *cs = "#version 430\nlayout(local_size_x=8,local_size_y=8) in;\nlayout(rgba8, binding=0) uniform image2D img;\n"
                         "void main(){ imageStore(img, ivec2(gl_GlobalInvocationID.xy), vec4(0,1,0,1)); }\n";
        GLuint sh = glCreateShader(GL_COMPUTE_SHADER);
        cpr = glCreateProgram();
        glShaderSource(sh, 1, &cs, NULL); glCompileShader(sh); glAttachShader(cpr, sh); glLinkProgram(cpr); glUseProgram(cpr);
        glBindImageTexture(0, t, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
        glDispatchCompute(N / 8, N / 8, 1); glMemoryBarrier(GL_ALL_BARRIER_BITS); glFinish(); glUseProgram(0);
    }
    /* ctx2 draws again with the SAME bindings (kwin does not re-bind the window texture every frame) */
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx2);
    glClearColor(0, 0, 1, 1); glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLES, 0, 3); glFinish();
    uint32_t second = sample_pixel();
    CHECK(second == 0xff00ff00u, "ctx2 sees ctx1's later storage write through its unchanged binding (%#x, stale red would be 0xff0000ff)", second);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx1);
    eglDestroyContext(dpy, ctx2);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setenv("EGL_PLATFORM", "surfaceless", 0);
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_display =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = get_display ? get_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL)
                                 : eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint major, minor;
    CHECK(dpy != EGL_NO_DISPLAY && eglInitialize(dpy, &major, &minor), "EGL initialized");
    eglBindAPI(EGL_OPENGL_API);
    const EGLint attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 3,
                            EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
    EGLContext ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs);
    g_dpy = dpy; g_ctx = ctx;
    CHECK(ctx != EGL_NO_CONTEXT, "GL 4.3 core context (vrend's level) created");
    if (ctx == EGL_NO_CONTEXT) return 1;
    CHECK(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx), "context current (surfaceless)");
    printf("renderer: %s\n", (const char *)glGetString(GL_RENDERER));

    GLuint scan = make_texture(true, GL_RGBA8), plain = make_texture(false, GL_RGBA8);
    clear_texture(scan, 0, 1, 0);
    clear_texture(plain, 0, 1, 0);
    CHECK(live_slices == 1, "only the SCANOUT-hinted image took a pool slice (slices=%u)", live_slices);

    struct export_payload p;
    int written;
    int rc = export_texture(dpy, ctx, plain, &p, &written);
    dump("plain", rc, written, &p);
    CHECK(rc == MESA_GLINTEROP_SUCCESS && written == (int)sizeof(p) && !p.ticket && p.words[1],
          "plain texture is refused with a reason (why=%#x)", p.words[1]);

    rc = export_texture(dpy, ctx, scan, &p, &written);
    dump("scanout", rc, written, &p);
    CHECK(rc == MESA_GLINTEROP_SUCCESS && written == (int)sizeof(p) && p.ticket && (p.words[0] || p.words[1]),
          "scanout texture exports a pinned direct-pool image (why=%#x create_why=%#x)",
          p.words[1], p.words[13]);
    if (p.ticket) {
        CHECK(p.words[5] == W && p.words[6] == H && p.words[7] == 1 && p.words[8] == 1 &&
              p.words[9] == 1 && p.words[10] == 1, "descriptor shape %ux%u", p.words[5], p.words[6]);
        printf("descriptor: format=%u usage=%#x flags=%#x tiling=%u align=%u extent=%u\n",
               p.words[11], p.words[12], p.words[13], p.words[14], p.words[4], p.words[2]);
        CHECK(p.words[11] == 37 || p.words[11] == 44, "format is R8G8B8A8_UNORM(37) or B8G8R8A8_UNORM(44)");
        {
            /* lavapipe reports a 256 B image alignment; the console's RADV 64 KiB.
             * The mapping alignment is the only host-driver-specific word. */
            uint32_t check[23];
            memcpy(check, p.words, sizeof(check));
            if (check[4] < 0x4000) check[4] = 0x10000;
            CHECK(ps5_zc_desc_check(check, W, H) == 0, "the compositor's ps5_zc_desc_check accepts the exported descriptor (reason=%u)", ps5_zc_desc_check(check, W, H));
        }
        CHECK(p.words[15] == 0xffffffffu && p.words[16] == 0x00ffffffu && p.words[17] == 1 && (p.words[22] & 1u),
              "modifier is DRM_FORMAT_MOD_INVALID, one plane, native-layout flag (the compositor's checks)");
        void (*release)(void *) = dlsym(RTLD_DEFAULT, "ps5wl_mesa_scanout_release");
        CHECK(release != NULL, "ps5wl_mesa_scanout_release is exported by libgallium");
        /* Zink replaces a texture's backing object when it first needs a bind its image was not created for
         * (add_resource_bind: storage image / mutable format).  The earlier export would then stay pinned by its
         * ticket but never be written again: a stale image presented as the scanout, with no error anywhere.
         * Patch 0015 creates the scanout resource with those binds from the start; the guest writes it through a
         * storage image here and the EXPORTED slice's pixels must change (and a fresh export name the same slice). */
        {
            struct export_payload q;
            int w2;
            const uint8_t *slice = (const uint8_t *)(uintptr_t)((uint64_t)p.words[0] | (uint64_t)p.words[1] << 32);
            const uint32_t extent = p.words[2];
            uint64_t h0 = 14695981039346656037ull, h1 = h0;
            for (uint32_t i = 0; i < extent; i++) h0 = (h0 ^ slice[i]) * 1099511628211ull;
            const char *cs = "#version 430\nlayout(local_size_x=8,local_size_y=8) in;\nlayout(rgba8, binding=0) uniform image2D img;\n"
                             "void main(){ imageStore(img, ivec2(gl_GlobalInvocationID.xy), vec4(0.5,0.25,0.75,1)); }\n";
            GLuint sh = glCreateShader(GL_COMPUTE_SHADER), pr = glCreateProgram();
            glShaderSource(sh, 1, &cs, NULL); glCompileShader(sh);
            glAttachShader(pr, sh); glLinkProgram(pr); glUseProgram(pr);
            glBindImageTexture(0, scan, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
            glDispatchCompute(W / 8, H / 8, 1); glMemoryBarrier(GL_ALL_BARRIER_BITS); glFinish();
            glUseProgram(0);
            for (uint32_t i = 0; i < extent; i++) h1 = (h1 ^ slice[i]) * 1099511628211ull;
            CHECK(h0 != h1, "a storage-image write by the guest reaches the EXPORTED slice (hash %llx -> %llx): the backing was not replaced",
                  (unsigned long long)h0, (unsigned long long)h1);
            rc = export_texture(dpy, ctx, scan, &q, &w2);
            CHECK(rc == MESA_GLINTEROP_SUCCESS && q.ticket && q.words[0] == p.words[0] && q.words[1] == p.words[1],
                  "a fresh export after the storage use names the same slice (why=%#x)", q.words[1]);
            if (q.ticket) { void (*rel)(void *) = dlsym(RTLD_DEFAULT, "ps5wl_mesa_scanout_release"); rel(q.ticket); }
        }
        /* The other ways a guest's commands reach a texture through vrend (clear, image copy, blit, a sampled
         * view of another format): none may replace the exported image either.  Each on its own fresh texture. */
        {
            static const char *names[] = {"glClearTexImage", "glCopyImageSubData", "glBlitFramebuffer nearest+flipped linear", "sampling a view of another format"};
            for (int op = 0; op < 4; op++) {
                struct export_payload b0, q;
                int w0, w2;
                GLuint t = make_texture(true, GL_RGBA8), other = make_texture(false, GL_RGBA8), fb = 0, fb2 = 0;
                const uint32_t px = 0xff336699u;
                clear_texture(t, 0, 1, 0);
                clear_texture(other, 1, 0, 1);
                export_texture(dpy, ctx, t, &b0, &w0);
                if (op == 0) {
                    glClearTexImage(t, 0, GL_RGBA, GL_UNSIGNED_BYTE, &px);
                } else if (op == 1) {
                    glCopyImageSubData(other, GL_TEXTURE_2D, 0, 0, 0, 0, t, GL_TEXTURE_2D, 0, 0, 0, 0, W, H, 1);
                } else if (op == 2) {
                    glGenFramebuffers(1, &fb); glGenFramebuffers(1, &fb2);
                    glBindFramebuffer(GL_READ_FRAMEBUFFER, fb); glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, other, 0);
                    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fb2); glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0);
                    glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
                    glBlitFramebuffer(0, 0, W, H, 0, H, W, 0, GL_COLOR_BUFFER_BIT, GL_LINEAR);
                    glBindFramebuffer(GL_FRAMEBUFFER, 0);
                } else {
                    GLuint view = 0, v, f, pg, vao;
                    const char *vs = "#version 430\nvoid main(){ vec2 p = vec2((gl_VertexID<<1)&2, gl_VertexID&2); gl_Position = vec4(p*2.0-1.0, 0, 1); }\n";
                    const char *fs = "#version 430\nlayout(binding=0) uniform sampler2D t;\nout vec4 o;\nvoid main(){ o = texelFetch(t, ivec2(gl_FragCoord.xy), 0); }\n";
                    glGenTextures(1, &view);
                    glTextureView(view, GL_TEXTURE_2D, t, GL_SRGB8_ALPHA8, 0, 1, 0, 1);
                    v = glCreateShader(GL_VERTEX_SHADER); f = glCreateShader(GL_FRAGMENT_SHADER); pg = glCreateProgram();
                    glShaderSource(v, 1, &vs, NULL); glCompileShader(v); glShaderSource(f, 1, &fs, NULL); glCompileShader(f);
                    glAttachShader(pg, v); glAttachShader(pg, f); glLinkProgram(pg); glUseProgram(pg);
                    glGenFramebuffers(1, &fb2); glBindFramebuffer(GL_FRAMEBUFFER, fb2);
                    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, other, 0);
                    glViewport(0, 0, W, H); glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, view);
                    glGenVertexArrays(1, &vao); glBindVertexArray(vao); glDrawArrays(GL_TRIANGLES, 0, 3);
                    glBindFramebuffer(GL_FRAMEBUFFER, 0); glUseProgram(0);
                }
                glFinish();
                rc = export_texture(dpy, ctx, t, &q, &w2);
                CHECK(rc == 0 && b0.ticket && q.ticket && q.words[0] == b0.words[0] && q.words[1] == b0.words[1],
                      "%s keeps the exported image (why=%#x)", names[op], q.words[1]);
                if (q.ticket) { void (*rel)(void *) = dlsym(RTLD_DEFAULT, "ps5wl_mesa_scanout_release"); rel(q.ticket); }
                if (b0.ticket) { void (*rel)(void *) = dlsym(RTLD_DEFAULT, "ps5wl_mesa_scanout_release"); rel(b0.ticket); }
                glDeleteTextures(1, &t); glDeleteTextures(1, &other); glFinish();
            }
        }
        cross_context_sampling(dpy, ctx);
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
        /* Frame 2 on the same texture, then free the GL texture while the
         * ticket still pins the image: the slice must survive until release. */
        clear_texture(scan, 1, 0, 0);
        const unsigned slices_before_delete = live_slices;       /* Zink recycles earlier textures' images lazily */
        glDeleteTextures(1, &scan);
        glFinish();
        CHECK(live_slices >= 1 && live_slices <= slices_before_delete, "slice pinned by the Mesa ticket after the GL texture is deleted (slices=%u, before %u)", live_slices, slices_before_delete);
        if (release) release(p.ticket);
        /* Zink frees an image when its last batch recycles; destroying the
         * context (gpud: renderer cleanup) must return every slice. */
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(dpy, ctx);
        CHECK(live_slices == 0, "slice returned once the ticket and the context are gone (slices=%u)", live_slices);
    }
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    printf("RESULT %s failures=%d\n", failures ? "FAIL" : "PASS", failures);
    return failures != 0;
}
#else
/* Minimal Vulkan loader: Zink only needs vkGetInstanceProcAddr/DeviceProcAddr. */
const char *getenv_icd(void) { return getenv("ZINK_TEST_ICD"); }
/* Loader-level query lavapipe leaves to the Vulkan loader: no layers. */
static int no_layers(unsigned *count, void *props) { (void)props; *count = 0; return 0; }
Fn vkGetInstanceProcAddr(void *instance, const char *name) {
    load();
    if (!instance && name && !strcmp(name, "vkEnumerateInstanceLayerProperties")) return (Fn)no_layers;
    if (!icd_gipa) return NULL;
    if (instance) last_instance = instance;
    return icd_gipa(instance, name);
}
Fn vkGetDeviceProcAddr(void *device, const char *name) {
    load();
    Fn (*gdpa)(void *, const char *) = (Fn (*)(void *, const char *))icd_gipa(last_instance, "vkGetDeviceProcAddr");
    return gdpa ? gdpa(device, name) : NULL;
}
#endif
