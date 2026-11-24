/* Integer export probe v3 (after intexport v2 showed that only a shader-CONSTANT integer reaches a colour target wrong on the console).
 * For each fp32-denormal-looking pattern V it draws full-screen into integer targets and reads the pixel back:
 *   rgba    RGBA32I  o = ivec4(V)                     (the v1/v2 const case)
 *   r32     R32I     o = V                            (export format 32_R)
 *   rgba_u  RGBA32UI o = uvec4(V)                     (unsigned)
 *   cond    RGBA32I  o = ivec4(z == 0 ? V : 0), z a uniform = 0   (an immediate selected by a scalar compare, a uniform load in the shader)
 *   branch  RGBA32I  o = ivec4(V); if (z != 0) o = u;           (a uniform-dependent branch around the immediate)
 *   two     2 x RGBA32I  o0 = ivec4(V), o1 = ivec4(V)           (two constant exports)
 *   alpha   RGBA32I  o = ivec4(0, 0, 0, V)                       (only the alpha channel carries the pattern: v2 showed it too in read_pixels)
 *   depth   RGBA32I  o = ivec4(V) plus a gl_FragDepth write: the shader exports through a different PS configuration
 *   input   RGBA32I  o = ivec4(V); if (gl_FragCoord.x > 100.0) o = ivec4(0);  (the shader reads a VGPR input; the immediate is selected, not folded)
 *   flatvar RGBA32I  vertex shader: flat out ivec4 f = ivec4(V); fragment shader: o = f   (the dEQP max_vertex_attribs_vertex shape)
 * Prints one line per value; exit 1 on any mismatch.   cc intexport3.c -o intexport3 -lEGL -lGL -ldl */
#define EGL_EGLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static GLuint compile(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[1024]; glGetShaderInfoLog(s, sizeof log, NULL, log); fprintf(stderr, "shader: %s\n%s\n", src, log); return 0; }
    return s;
}
static GLuint program_vs(const char *vs_src, const char *fs);
static GLuint program(const char *fs)
{
    static const char *vs = "#version 430 core\nvoid main(){ vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
    return program_vs(vs, fs);
}
static GLuint program_vs(const char *vs_src, const char *fs)
{
    GLuint p = glCreateProgram();
    glAttachShader(p, compile(GL_VERTEX_SHADER, vs_src));
    glAttachShader(p, compile(GL_FRAGMENT_SHADER, fs));
    glLinkProgram(p);
    GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    return ok ? p : 0;
}

struct target { GLuint fbo, rb[2]; GLenum fmt, read_fmt, read_type; int n; };
static int make_target(struct target *t, GLenum fmt, GLenum read_fmt, GLenum read_type, int n)
{
    t->fmt = fmt; t->read_fmt = read_fmt; t->read_type = read_type; t->n = n;
    glGenFramebuffers(1, &t->fbo); glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
    glGenRenderbuffers(n, t->rb);
    for (int i = 0; i < n; i++) {
        glBindRenderbuffer(GL_RENDERBUFFER, t->rb[i]);
        glRenderbufferStorage(GL_RENDERBUFFER, fmt, 4, 4);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, GL_RENDERBUFFER, t->rb[i]);
    }
    if (n == 2) { GLenum bufs[2] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 }; glDrawBuffers(2, bufs); }
    return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}
static void clear(const struct target *t)
{
    for (int i = 0; i < t->n; i++) {
        if (t->read_type == GL_UNSIGNED_INT) { const GLuint c[4] = { 0x55555555, 0x55555555, 0x55555555, 0x55555555 }; glClearBufferuiv(GL_COLOR, i, c); }
        else { const GLint c[4] = { 0x55555555, 0x55555555, 0x55555555, 0x55555555 }; glClearBufferiv(GL_COLOR, i, c); }
    }
}
/* the value of the pixel (1,1) of attachment `which`, channel 0, and its alpha (channel 3, or channel 0 for R32I) */
static void draw_read(const struct target *t, GLuint prog, int which, uint32_t out[4])
{
    glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
    clear(t);
    glUseProgram(prog);
    GLint zl = glGetUniformLocation(prog, "z"); if (zl >= 0) glUniform1i(zl, 0);
    GLint ul = glGetUniformLocation(prog, "u"); if (ul >= 0) glUniform4i(ul, 7, 7, 7, 7);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glReadBuffer(GL_COLOR_ATTACHMENT0 + which);
    memset(out, 0xee, 16);
    glReadPixels(1, 1, 1, 1, t->read_fmt, t->read_type, out);
}

int main(void)
{
    PFNEGLGETPLATFORMDISPLAYEXTPROC gd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = gd ? gd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL) : eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj, min;
    if (!eglInitialize(dpy, &maj, &min)) return 2;
    eglBindAPI(EGL_OPENGL_API);
    EGLint ca[] = { EGL_SURFACE_TYPE, 0, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE };
    EGLConfig cfg; EGLint n = 0;
    eglChooseConfig(dpy, ca, &cfg, 1, &n);
    EGLint xa[] = { EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 3, EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, n ? cfg : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, xa);
    if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) { printf("no context 0x%x\n", eglGetError()); return 3; }
    printf("RENDERER %s\n", glGetString(GL_RENDERER));
    GLuint vao; glGenVertexArrays(1, &vao); glBindVertexArray(vao);
    glViewport(0, 0, 4, 4);
    struct target rgba, r32, rgbau, two;
    if (!make_target(&rgba, GL_RGBA32I, GL_RGBA_INTEGER, GL_INT, 1) || !make_target(&r32, GL_R32I, GL_RED_INTEGER, GL_INT, 1) ||
        !make_target(&rgbau, GL_RGBA32UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT, 1) || !make_target(&two, GL_RGBA32I, GL_RGBA_INTEGER, GL_INT, 2)) {
        printf("fbo incomplete\n"); return 4;
    }
    static const uint32_t values[] = { 1, 2, 16, 1000, 0x7fffff, 0x80000001u, 0x800000, 0x12345678 };
    static const char *names[] = { "rgba", "r32", "rgba_u", "cond", "branch", "two0", "two1", "alpha", "depth", "input", "flatvar" };
    int bad = 0;
    for (unsigned i = 0; i < sizeof values / sizeof values[0]; i++) {
        const uint32_t v = values[i];
        char fs[11][420], vsflat[420];
        snprintf(fs[0], sizeof fs[0], "#version 430 core\nout ivec4 o; void main(){ o = ivec4(%d); }\n", (int32_t)v);
        snprintf(fs[1], sizeof fs[1], "#version 430 core\nout int o; void main(){ o = %d; }\n", (int32_t)v);
        snprintf(fs[2], sizeof fs[2], "#version 430 core\nout uvec4 o; void main(){ o = uvec4(%uu); }\n", v);
        snprintf(fs[3], sizeof fs[3], "#version 430 core\nuniform int z; out ivec4 o; void main(){ o = ivec4(z == 0 ? %d : 0); }\n", (int32_t)v);
        snprintf(fs[4], sizeof fs[4], "#version 430 core\nuniform int z; uniform ivec4 u; out ivec4 o; void main(){ o = ivec4(%d); if (z != 0) o = u; }\n", (int32_t)v);
        snprintf(fs[5], sizeof fs[5], "#version 430 core\nlayout(location=0) out ivec4 o0; layout(location=1) out ivec4 o1; void main(){ o0 = ivec4(%d); o1 = ivec4(%d); }\n", (int32_t)v, (int32_t)v);
        snprintf(fs[7], sizeof fs[7], "#version 430 core\nout ivec4 o; void main(){ o = ivec4(0, 0, 0, %d); }\n", (int32_t)v);
        snprintf(fs[8], sizeof fs[8], "#version 430 core\nout ivec4 o; void main(){ gl_FragDepth = 0.5; o = ivec4(%d); }\n", (int32_t)v);
        snprintf(fs[9], sizeof fs[9], "#version 430 core\nout ivec4 o; void main(){ o = ivec4(%d); if (gl_FragCoord.x > 100.0) o = ivec4(0); }\n", (int32_t)v);
        snprintf(fs[10], sizeof fs[10], "#version 430 core\nflat in ivec4 f; out ivec4 o; void main(){ o = f; }\n");
        snprintf(vsflat, sizeof vsflat, "#version 430 core\nflat out ivec4 f; void main(){ vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); f = ivec4(%d); }\n", (int32_t)v);
        const struct target *tg[11] = { &rgba, &r32, &rgbau, &rgba, &rgba, &two, &two, &rgba, &rgba, &rgba, &rgba };
        const int which[11] = { 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0 };
                printf("0x%08x", v);
        for (int k = 0; k < 11; k++) {
            const int fsi = k == 6 ? 5 : k;
            if (k == 6) { /* second attachment of the same draw: read after the k==5 draw, no new draw */
                uint32_t out[4]; glBindFramebuffer(GL_FRAMEBUFFER, two.fbo); glReadBuffer(GL_COLOR_ATTACHMENT1);
                glReadPixels(1, 1, 1, 1, GL_RGBA_INTEGER, GL_INT, out);
                printf(" %s=%s(%08x)", names[k], out[0] == v ? "ok" : "BAD", out[0]); bad += out[0] != v; continue;
            }
            GLuint p = k == 10 ? program_vs(vsflat, fs[10]) : program(fs[fsi]);
            if (!p) { printf(" %s=nocompile", names[k]); bad++; continue; }
            uint32_t out[4];
            draw_read(tg[k], p, which[k], out);
            /* every channel the target has must carry the pattern (R32I has only R); on a mismatch print all four read values */
            const int nch = tg[k]->fmt == GL_R32I ? 1 : 4;
            int good = 1;
            for (int c = 0; c < nch; c++) good &= out[c] == (k == 7 && c < 3 ? 0u : v);
            if (good) printf(" %s=ok", names[k]);
            else printf(" %s=BAD(%08x,%08x,%08x,%08x)", names[k], out[0], out[1], out[2], out[3]);
            bad += !good;
            glDeleteProgram(p);
        }
        printf("\n");
    }
    printf("%s (%d mismatches)\n", bad ? "FAIL" : "PASS", bad);
    return bad ? 1 : 0;
}
