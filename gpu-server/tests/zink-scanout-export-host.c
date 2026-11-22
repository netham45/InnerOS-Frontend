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
        /* Frame 2 on the same texture, then free the GL texture while the
         * ticket still pins the image: the slice must survive until release. */
        clear_texture(scan, 1, 0, 0);
        glDeleteTextures(1, &scan);
        glFinish();
        CHECK(live_slices == 1, "slice pinned by the Mesa ticket after the GL texture is deleted");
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
