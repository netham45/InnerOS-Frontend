/* Dump GL integer state (every GL max/min/num/bits pname found in the GL headers) plus renderer strings and internalformat queries, one line each,
 * so two routes (direct Zink vs gpud/virgl) can be diffed: a capability a guest app reads as 0/garbage/INVALID shows up as a difference.
 *   cc glcaps.c -o glcaps -lEGL -lGL -ldl     usage: glcaps [core|compat]  */
#define EGL_EGLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdio.h>
#include <string.h>
#include "glcaps_names.h"

int main(int argc, char **argv)
{
    const int core = argc > 1 && !strcmp(argv[1], "core");
    PFNEGLGETPLATFORMDISPLAYEXTPROC gd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = gd ? gd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL) : eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj, min;
    if (!eglInitialize(dpy, &maj, &min)) return 2;
    eglBindAPI(EGL_OPENGL_API);
    EGLint ca[] = { EGL_SURFACE_TYPE, 0, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE };
    EGLConfig cfg; EGLint n = 0;
    eglChooseConfig(dpy, ca, &cfg, 1, &n);
    EGLint xa[] = { EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 3, EGL_CONTEXT_OPENGL_PROFILE_MASK, core ? EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT : EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, n ? cfg : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, core || 1 ? xa : NULL);
    if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) { printf("no context 0x%x\n", eglGetError()); return 3; }
    printf("VERSION %s\nRENDERER %s\nVENDOR %s\nGLSL %s\n", glGetString(GL_VERSION), glGetString(GL_RENDERER), glGetString(GL_VENDOR), glGetString(GL_SHADING_LANGUAGE_VERSION));
    GLint ne = 0; glGetIntegerv(GL_NUM_EXTENSIONS, &ne);
    for (int i = 0; i < ne; i++) printf("EXT %s\n", glGetStringi(GL_EXTENSIONS, i));
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
        GLint v[16] = {0}; GLint64 v64[4] = {0}; GLfloat f[4] = {0};
        while (glGetError()) ;
        glGetIntegerv(names[i].v, v);
        GLenum e1 = glGetError();
        glGetInteger64v(names[i].v, v64);
        GLenum e2 = glGetError();
        glGetFloatv(names[i].v, f);
        GLenum e3 = glGetError();
        if (e1 && e2 && e3) continue;       /* not a state variable in this context */
        printf("%s 0x%x i=%d,%d e=%x i64=%lld e=%x f=%g e=%x\n", names[i].n, names[i].v, v[0], v[1], e1, (long long)v64[0], e2, f[0], e3);
    }
    static const GLenum fmts[] = { GL_RGBA8, GL_RGB8, GL_SRGB8_ALPHA8, GL_DEPTH_COMPONENT24, GL_DEPTH24_STENCIL8, GL_DEPTH_COMPONENT32F, GL_RGBA16F, GL_RGBA32F, GL_R8, GL_RG8, GL_COMPRESSED_RGBA_S3TC_DXT5_EXT };
    static const GLenum tg[] = { GL_TEXTURE_2D, GL_TEXTURE_2D_MULTISAMPLE, GL_RENDERBUFFER, GL_TEXTURE_CUBE_MAP };
    for (unsigned t = 0; t < 4; t++) for (unsigned i = 0; i < sizeof fmts / sizeof fmts[0]; i++) {
        GLint cnt = -77, s[16] = {0}, sup = -77;
        while (glGetError()) ;
        glGetInternalformativ(tg[t], fmts[i], GL_NUM_SAMPLE_COUNTS, 1, &cnt);
        GLenum e = glGetError();
        if (!e && cnt > 0 && cnt <= 16) glGetInternalformativ(tg[t], fmts[i], GL_SAMPLES, cnt, s);
        GLenum e2 = glGetError();
        glGetInternalformativ(tg[t], fmts[i], GL_INTERNALFORMAT_SUPPORTED, 1, &sup);
        GLenum e3 = glGetError();
        printf("IFQ target=0x%x fmt=0x%x nsamples=%d e=%x s0=%d s1=%d e=%x supported=%d e=%x\n", tg[t], fmts[i], cnt, e, s[0], s[1], e2, sup, e3);
    }
    return 0;
}
