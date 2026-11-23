/* Two GL clients for the "vrend compiles without the renderer lock" measurement (gpu-server/core/patches/0056):
 *   storm N     N rounds of: compile + link a big, distinct fragment shader, draw once, glFinish. Prints ms per round.
 *   draws N     N frames of 160 small draws with program, texture and uniform changes between them, one glFlush per frame (the
 *               shape of a game's submit); read the server's draw cost from phase-hist gl-submit (avg_draw_us) or perf.
 *   probe N [idskip]  N tiny draws, each followed by glFinish (one SUBMIT_CMD2 + fence round trip each). Prints round trip p50/p99/max in us.
 * Run one storm and one probe against the same gpud (conformance/tools/compile_storm.py): the probe's tail is how long another client
 * waits behind the storm's compiles.
 *   cc compilestorm.c -o compilestorm -lEGL -lGL -ldl */
#define EGL_EGLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

int main(int argc, char **argv)
{
    if (argc < 3) return 64;
    const int draws = !strcmp(argv[1], "draws");
    const int storm = !strcmp(argv[1], "storm"), n = atoi(argv[2]), lines = storm && argc > 3 ? atoi(argv[3]) : 4000;
    /* The harness guest has no kernel to hand out global resource ids: every client process counts from 1, so two concurrent clients
     * collide (CREATE_GLOBAL refused rc=17). The probe therefore burns `idskip` ids on throw-away textures first. */
    const int idskip = !storm && argc > 3 ? atoi(argv[3]) : 0;
    PFNEGLGETPLATFORMDISPLAYEXTPROC gd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = gd ? gd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL) : eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj, min;
    if (!eglInitialize(dpy, &maj, &min)) return 2;
    eglBindAPI(EGL_OPENGL_API);
    EGLint ca[] = { EGL_SURFACE_TYPE, 0, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE };
    EGLConfig cfg; EGLint nc = 0;
    eglChooseConfig(dpy, ca, &cfg, 1, &nc);
    EGLint xa[] = { EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 3, EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, nc ? cfg : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, xa);
    if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) { printf("no GL context 0x%x\n", eglGetError()); return 3; }
    GLuint fbo0;
    glGenFramebuffers(1, &fbo0); glBindFramebuffer(GL_FRAMEBUFFER, fbo0);
    for (int i = 0; i < idskip; i++) {          /* a texture only becomes a resource (and takes an id) once it is rendered to */
        GLuint t;
        glGenTextures(1, &t); glBindTexture(GL_TEXTURE_2D, t);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    GLuint tex, fbo;
    glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glViewport(0, 0, 16, 16);
    GLuint vao; glGenVertexArrays(1, &vao); glBindVertexArray(vao);
    const char *vs = "#version 330\nvoid main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);gl_Position=vec4(p*2.0-1.0,0,1);}";
    if (draws) {
        const char *dvs = "#version 330\nuniform vec4 u; layout(location=0) in vec2 p; out vec2 uv; void main(){uv=p*0.5+0.5;gl_Position=vec4(p*0.1+u.xy,0,1);}";
        const char *dfs = "#version 330\nuniform sampler2D t; uniform vec4 c; in vec2 uv; out vec4 o; void main(){o=texture(t,uv)*c;}";
        GLuint prog[2];
        for (int i = 0; i < 2; i++) {
            char fsx[512]; snprintf(fsx, sizeof fsx, "%s", dfs);
            if (i) { fsx[sizeof fsx - 1] = 0; char *q = strstr(fsx, "*c;"); if (q) memcpy(q, "+c;", 3); }
            const char *fp = fsx;
            GLuint sv = glCreateShader(GL_VERTEX_SHADER), sf = glCreateShader(GL_FRAGMENT_SHADER); prog[i] = glCreateProgram();
            glShaderSource(sv, 1, &dvs, NULL); glCompileShader(sv); glShaderSource(sf, 1, &fp, NULL); glCompileShader(sf);
            glAttachShader(prog[i], sv); glAttachShader(prog[i], sf); glLinkProgram(prog[i]);
        }
        GLuint tx[2];
        glGenTextures(2, tx);
        for (int i = 0; i < 2; i++) {
            unsigned char px[16 * 16 * 4]; memset(px, 40 + i * 100, sizeof px);
            glBindTexture(GL_TEXTURE_2D, tx[i]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
        }
        static const float tri[] = { -1, -1, 1, -1, 0, 1 };
        GLuint vb; glGenBuffers(1, &vb); glBindBuffer(GL_ARRAY_BUFFER, vb); glBufferData(GL_ARRAY_BUFFER, sizeof tri, tri, GL_STATIC_DRAW);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, NULL); glEnableVertexAttribArray(0);
        const double td0 = now();
        for (int f = 0; f < n; f++) {
            for (int d = 0; d < 160; d++) {
                glUseProgram(prog[d & 1]);
                glBindTexture(GL_TEXTURE_2D, tx[(d >> 1) & 1]);
                glUniform4f(glGetUniformLocation(prog[d & 1], "u"), (d % 8) * 0.1f - 0.4f, (d % 5) * 0.1f - 0.2f, 0, 0);
                glUniform4f(glGetUniformLocation(prog[d & 1], "c"), 1, 1, 1, 1);
                glDrawArrays(GL_TRIANGLES, 0, 3);
            }
            glFlush();
        }
        glFinish();
        printf("draws: %d frames x 160 draws, %.3f ms/frame client side\n", n, (now() - td0) * 1e3 / n);
        return 0;
    }
    double *us = calloc(n, sizeof(double));
    int bad = 0;
    GLuint small = 0;
    if (!storm) {
        const char *fs = "#version 330\nout vec4 o; void main(){o=vec4(0.25,0.5,0.75,1.0);}";
        GLuint sv = glCreateShader(GL_VERTEX_SHADER), sf = glCreateShader(GL_FRAGMENT_SHADER); small = glCreateProgram();
        glShaderSource(sv, 1, &vs, NULL); glCompileShader(sv); glShaderSource(sf, 1, &fs, NULL); glCompileShader(sf);
        glAttachShader(small, sv); glAttachShader(small, sf); glLinkProgram(small); glUseProgram(small);
    }
    char *src = malloc((size_t)lines * 96 + 256);
    const double t_all = now();
    for (int i = 0; i < n; i++) {
        const double t0 = now();
        if (storm) {
            size_t len = (size_t)sprintf(src, "#version 330\nuniform float u; out vec4 o; void main(){ float x = u + %d.0;\n", i);
            for (int k = 0; k < lines; k++)
                len += (size_t)sprintf(src + len, " x = sin(x * %d.%03d + cos(x + %d.%03d)) * 0.5 + x * 0.25 + %d.0;\n", (i * 7 + k) % 61 + 1, (i * 13 + k * 3) % 29 * 31 % 1000, k % 13 + 1, (k * 17 + i) % 23 * 41 % 1000, (i + k) % 5);
            sprintf(src + len, " o = vec4(fract(x), 0.5, 0.25, 1.0); }\n");
            GLuint sv = glCreateShader(GL_VERTEX_SHADER), sf = glCreateShader(GL_FRAGMENT_SHADER), pr = glCreateProgram();
            const char *sp = src;
            glShaderSource(sv, 1, &vs, NULL); glCompileShader(sv); glShaderSource(sf, 1, &sp, NULL); glCompileShader(sf);
            glAttachShader(pr, sv); glAttachShader(pr, sf); glLinkProgram(pr);
            GLint ok = 0; glGetProgramiv(pr, GL_LINK_STATUS, &ok);
            if (!ok) { bad++; printf("round %d: link failed\n", i); }
            glUseProgram(pr);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glFinish();
            glDeleteProgram(pr); glDeleteShader(sv); glDeleteShader(sf);
        } else {
            glDrawArrays(GL_TRIANGLES, 0, 3);
            unsigned char px[4];
            glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);   /* a read back is a full round trip */
            if (px[0] != 64 || px[1] != 128 || px[2] != 191) { if (bad++ < 3) printf("probe %d: pixel %u,%u,%u\n", i, px[0], px[1], px[2]); }
        }
        us[i] = (now() - t0) * 1e6;
    }
    const double total = now() - t_all;
    qsort(us, n, sizeof(double), cmp);
    if (storm)
        printf("storm: %d rounds of %d-line shaders, %.1f ms/round, max %.1f ms, %d failures\n", n, lines, total * 1e3 / n, us[n - 1] / 1e3, bad);
    else
        printf("probe: %d round trips p50=%.0f p99=%.0f max=%.0f us (wall %.2f s), %d wrong pixels\n", n, us[n / 2], us[(size_t)(n * 0.99)], us[n - 1], total, bad);
    return bad ? 1 : 0;
}
