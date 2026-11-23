/* Depth renderbuffer precision as the client sees it: GL_DEPTH_BITS, and the float/uint read-back of a cleared 0.5 and 1.0.
 *   cc depthbits.c -o depthbits -lEGL -lGL -ldl */
#define EGL_EGLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdio.h>
int main(void)
{
    PFNEGLGETPLATFORMDISPLAYEXTPROC gd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = gd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL); EGLint a, b; eglInitialize(dpy, &a, &b); eglBindAPI(EGL_OPENGL_API);
    EGLint ca[] = { EGL_SURFACE_TYPE, 0, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE }; EGLConfig cfg; EGLint nc = 0; eglChooseConfig(dpy, ca, &cfg, 1, &nc);
    EGLint xa[] = { EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 3, EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, nc ? cfg : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, xa);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
    const GLenum fmts[] = { GL_DEPTH_COMPONENT, GL_DEPTH_COMPONENT16, GL_DEPTH_COMPONENT24, GL_DEPTH_COMPONENT32, GL_DEPTH24_STENCIL8 };
    const char *names[] = { "DEPTH_COMPONENT", "D16", "D24", "D32", "D24S8" };
    for (int i = 0; i < 5; i++) {
        GLuint fb, rb; glGenFramebuffers(1, &fb); glGenRenderbuffers(1, &rb); glBindFramebuffer(GL_FRAMEBUFFER, fb); glBindRenderbuffer(GL_RENDERBUFFER, rb);
        glRenderbufferStorage(GL_RENDERBUFFER, fmts[i], 16, 16);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, fmts[i] == GL_DEPTH24_STENCIL8 ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb);
        glDrawBuffer(GL_NONE); glReadBuffer(GL_NONE);
        GLint bits = 0; glGetIntegerv(GL_DEPTH_BITS, &bits);
        printf("%-16s status 0x%x bits %d:", names[i], glCheckFramebufferStatus(GL_FRAMEBUFFER), bits);
        double clear[] = { 0.5, 1.0 };
        for (int c = 0; c < 2; c++) {
            glClearDepth(clear[c]); glClear(GL_DEPTH_BUFFER_BIT);
            float f; unsigned u; glReadPixels(3, 3, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &f); glReadPixels(3, 3, 1, 1, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, &u);
            printf("  %.1f -> float %.7f uint 0x%08x", clear[c], f, u);
        }
        printf("\n");
    }
    return 0;
}
