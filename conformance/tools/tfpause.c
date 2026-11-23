/* Transform feedback on/off rendering equality, with the GL call pattern vrend uses (bind TF object, resume, draw, pause per draw) vs
 * a plain begin..end.  Many tiny random triangles: a rasterisation difference shows up as differing pixels.
 *   cc tfpause.c -o tfpause -lEGL -lGL -ldl; run directly (Zink) or on the virgl client. */
#define EGL_EGLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static float frand(unsigned *s) { *s = *s * 1664525u + 1013904223u; return ((*s >> 8) & 0xffff) / 32768.0f - 1.0f; }

static void draw_all(GLuint tfo, int mode, int n, const int *counts, int calls)
{
    int off = 0;
    if (mode == 1) { glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, tfo); glBeginTransformFeedback(GL_TRIANGLES); }
    for (int i = 0; i < calls; i++) {
        if (mode == 2) { glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, tfo); if (i == 0) glBeginTransformFeedback(GL_TRIANGLES); else glResumeTransformFeedback(); }
        glDrawArrays(GL_TRIANGLES, off, counts[i]);
        if (mode == 2) { glPauseTransformFeedback(); glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, 0); }
        off += counts[i];
    }
    if (mode == 1) { glEndTransformFeedback(); glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, 0); }
    if (mode == 2) { glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, tfo); glEndTransformFeedback(); glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, 0); }
    (void)n;
}

int main(void)
{
    PFNEGLGETPLATFORMDISPLAYEXTPROC gd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = gd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    EGLint a, b; eglInitialize(dpy, &a, &b); eglBindAPI(EGL_OPENGL_API);
    EGLint ca[] = { EGL_SURFACE_TYPE, 0, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE }; EGLConfig cfg; EGLint nc = 0;
    eglChooseConfig(dpy, ca, &cfg, 1, &nc);
    EGLint xa[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 3, EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, nc ? cfg : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, xa);
    if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) { printf("no context\n"); return 2; }
    printf("renderer: %s\n", glGetString(GL_RENDERER));
    GLuint tex, fbo, vbo, vao, tfb, tfo, pr, sv, sf;
    glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex); glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 128, 128, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo); glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glViewport(0, 0, 128, 128);
    const char *vs = "#version 330 compatibility\nlayout(location=0) in vec4 p; layout(location=1) in float a; layout(location=2) in float b; smooth out float v_varA; smooth out float v_varB; void main(){v_varA=a;v_varB=b;gl_Position=p;}";
    const char *fs = "#version 330 compatibility\nsmooth in float v_varA; smooth in float v_varB; out vec4 o; void main(){vec4 res=vec4(0.0); res+=vec4(v_varA); res+=vec4(v_varB); o=res*vec4(0.01)+vec4(0.5);}";
    sv = glCreateShader(GL_VERTEX_SHADER); sf = glCreateShader(GL_FRAGMENT_SHADER); pr = glCreateProgram();
    glShaderSource(sv, 1, &vs, NULL); glCompileShader(sv); glShaderSource(sf, 1, &fs, NULL); glCompileShader(sf);
    glAttachShader(pr, sv); glAttachShader(pr, sf);
    const char *vary[] = { "v_varA", "v_varB" }; glTransformFeedbackVaryings(pr, 2, vary, GL_SEPARATE_ATTRIBS);
    glLinkProgram(pr); glUseProgram(pr);
    int bad_total = 0, runs = 0;
    for (unsigned seed = 1; seed <= (getenv("TF_SEEDS") ? (unsigned)atoi(getenv("TF_SEEDS")) : 60u); seed++) {
        unsigned s = seed * 7919u;
        static const int counts[] = { 65, 135, 74, 16, 226, 9, 174 };
        int total = 0; for (int i = 0; i < 7; i++) total += counts[i];
        float *verts = malloc(total * 24);
        for (int i = 0; i < total; i++) { float *q = verts + i * 6; q[0] = frand(&s) * 1.2f; q[1] = frand(&s) * 1.2f; q[2] = frand(&s) * 1.2f; q[3] = 1.05f + frand(&s) * 0.95f; q[4] = frand(&s) * 1e5f; q[5] = frand(&s) * 1e5f; }
        if (getenv("TF_VBO")) { glGenVertexArrays(1, &vao); glBindVertexArray(vao); }
        if (getenv("TF_VBO")) { glGenBuffers(1, &vbo); glBindBuffer(GL_ARRAY_BUFFER, vbo); glBufferData(GL_ARRAY_BUFFER, total * 24, verts, GL_STATIC_DRAW);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 24, 0); glVertexAttribPointer(1, 1, GL_FLOAT, GL_FALSE, 24, (void *)16); glVertexAttribPointer(2, 1, GL_FLOAT, GL_FALSE, 24, (void *)20); } else { vbo = 0; glBindBuffer(GL_ARRAY_BUFFER, 0); glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 24, verts); glVertexAttribPointer(1, 1, GL_FLOAT, GL_FALSE, 24, verts + 4); glVertexAttribPointer(2, 1, GL_FLOAT, GL_FALSE, 24, verts + 5); }
        glEnableVertexAttribArray(0); glEnableVertexAttribArray(1); glEnableVertexAttribArray(2);
        GLuint tfb2; glGenBuffers(1, &tfb); glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, tfb); glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, total * 4 * 3 + 64, NULL, GL_DYNAMIC_READ);
        glGenBuffers(1, &tfb2); glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, tfb2); glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, total * 4 * 3 + 64, NULL, GL_DYNAMIC_READ);
        glGenTransformFeedbacks(1, &tfo); glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, tfo); glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, tfb); glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 1, tfb2); glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, 0);
        unsigned char img[3][128 * 128 * 4];
        for (int mode = 0; mode < 3; mode++) {
            glClearColor(0, 0, 0, 0); glClear(GL_COLOR_BUFFER_BIT);
            GLuint q; glGenQueries(1, &q); if (mode) glBeginQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, q);
            draw_all(tfo, total, total, counts, 7);
            if (mode) { glEndQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN); GLuint r; glGetQueryObjectuiv(q, GL_QUERY_RESULT, &r); } glDeleteQueries(1, &q);
            glReadPixels(0, 0, 128, 128, GL_RGBA, GL_UNSIGNED_BYTE, img[mode]);
        }
        for (int m = 1; m < 3; m++) {
            int bad = 0; for (int i = 0; i < 128 * 128; i++) if (memcmp(img[0] + i * 4, img[m] + i * 4, 4)) bad++;
            if (bad) printf("seed %u mode %s: %d differing pixels\n", seed, m == 1 ? "begin-end" : "vrend-pause-resume", bad);
            bad_total += bad;
        }
        runs++;
        if (vbo) glDeleteBuffers(1, &vbo); glDeleteBuffers(1, &tfb); glDeleteBuffers(1, &tfb2); if (getenv("TF_VBO")) glDeleteVertexArrays(1, &vao); glDeleteTransformFeedbacks(1, &tfo);
        free(verts);
    }
    printf("%d seeds, %d differing pixels in total\n", runs, bad_total);
    return bad_total != 0;
}
