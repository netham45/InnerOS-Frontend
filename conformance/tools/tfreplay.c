/* Replay one iteration of dEQP's transform feedback test (dumped by the instrumented es3fTransformFeedbackTests.cpp: TF_DUMP=file)
 * as plain GLES3: draws with TF enabled / paused per the dump, then without, and reports differing pixels.
 *   cc tfreplay.c -o tfreplay -lEGL -lGLESv2 -ldl ; tfreplay dump.txt [variant] */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    FILE *f = fopen(argv[1], "r"); char *line = malloc(1 << 22), hdr[1024] = "";
    unsigned char *data = NULL; size_t dlen = 0;
    while (fgets(line, 1 << 22, f)) {
        if (!strncmp(line, "ITER", 4)) { strncpy(hdr, line, sizeof(hdr) - 1); }
        else if (!strncmp(line, "DATA ", 5)) { dlen = (strlen(line) - 6) / 2; free(data); data = malloc(dlen); for (size_t i = 0; i < dlen; i++) { unsigned v; sscanf(line + 5 + 2 * i, "%2x", &v); data[i] = (unsigned char)v; } }
    }
    int stride, inputs, calls, vx, vy, vw, vh; sscanf(hdr, "ITER stride=%d inputs=%d calls=%d viewport=%d,%d,%d,%d", &stride, &inputs, &calls, &vx, &vy, &vw, &vh);
    int cnt[64], en[64]; char *o = strstr(hdr, "offs:") + 5;
    for (int i = 0; i < calls; i++) { int c, e; sscanf(o, " %d/%d", &c, &e); cnt[i] = c; en[i] = e; o = strchr(o + 1, ' '); }
    int variant = argc > 2 ? atoi(argv[2]) : 0;
    printf("iteration: stride %d inputs %d calls %d viewport %d,%d %dx%d variant %d\n", stride, inputs, calls, vx, vy, vw, vh, variant);

    PFNEGLGETPLATFORMDISPLAYEXTPROC gd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = gd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL); EGLint a, b; eglInitialize(dpy, &a, &b); eglBindAPI(EGL_OPENGL_ES_API);
    EGLint ca[] = { EGL_SURFACE_TYPE, 0, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE }; EGLConfig cfg; EGLint nc = 0; eglChooseConfig(dpy, ca, &cfg, 1, &nc);
    EGLint xa[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, nc ? cfg : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, xa);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
    printf("renderer: %s\n", glGetString(GL_RENDERER));
    GLuint tex, fbo, rb, pr, sv, sf, tfo, tfb[2], q;
    glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex); glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenRenderbuffers(1, &rb); glBindRenderbuffer(GL_RENDERBUFFER, rb); glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, 256, 256);
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb);
    const char *vs = "#version 300 es\nin highp vec4 a_position; in highp float a_varA; in highp float a_varB; smooth out highp float v_varA; smooth out highp float v_varB; void main(){gl_Position=a_position; v_varA=a_varA; v_varB=a_varB;}";
    const char *fs = "#version 300 es\nlayout(location=0) out mediump vec4 o_color; uniform highp vec4 u_scale; uniform highp vec4 u_bias; smooth in highp float v_varA; smooth in highp float v_varB; void main(){highp vec4 res=vec4(0.0); res+=vec4(v_varA); res+=vec4(v_varB); o_color=res*u_scale+u_bias;}";
    sv = glCreateShader(GL_VERTEX_SHADER); sf = glCreateShader(GL_FRAGMENT_SHADER); pr = glCreateProgram();
    glShaderSource(sv, 1, &vs, NULL); glCompileShader(sv); glShaderSource(sf, 1, &fs, NULL); glCompileShader(sf);
    glAttachShader(pr, sv); glAttachShader(pr, sf);
    const char *vary[] = { "v_varA", "v_varB" }; glTransformFeedbackVaryings(pr, 2, vary, GL_SEPARATE_ATTRIBS); glLinkProgram(pr);
    glGenTransformFeedbacks(1, &tfo); glGenBuffers(2, tfb); glGenQueries(1, &q);
    glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, tfo);
    for (int i = 0; i < 2; i++) { glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, tfb[i]); glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, 4 * inputs + 64, NULL, GL_DYNAMIC_READ); glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, i, tfb[i]); }
    glEnableVertexAttribArray(glGetAttribLocation(pr, "a_position")); glEnableVertexAttribArray(glGetAttribLocation(pr, "a_varA")); glEnableVertexAttribArray(glGetAttribLocation(pr, "a_varB"));
    glVertexAttribPointer(glGetAttribLocation(pr, "a_position"), 4, GL_FLOAT, GL_FALSE, stride, data);
    glVertexAttribPointer(glGetAttribLocation(pr, "a_varA"), 1, GL_FLOAT, GL_FALSE, stride, data + 16);
    glVertexAttribPointer(glGetAttribLocation(pr, "a_varB"), 1, GL_FLOAT, GL_FALSE, stride, data + 20);
    glViewport(vx, vy, vw, vh); glUseProgram(pr);
    float sc[4] = { .01f, .01f, .01f, .01f }, bi[4] = { .5f, .5f, .5f, .5f };
    glUniform4fv(glGetUniformLocation(pr, "u_scale"), 1, sc); glUniform4fv(glGetUniformLocation(pr, "u_bias"), 1, bi);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    int off = 0, started = 0, paused = 0;
    /* variant 0: dEQP's sequence; 1: no transform feedback at all (two plain passes); 2: every draw captured (no pause);
     * 3: TF active but all draws paused; 4: dEQP's sequence without the query */
    if (variant != 1) {
        if (variant != 4) glBeginQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, q);
        glBeginTransformFeedback(GL_TRIANGLES); started = 1;
        if (variant == 3 || (variant != 2 && !en[0])) { glPauseTransformFeedback(); paused = 1; }
        for (int i = 0; i < calls; i++) {
            int want = variant == 2 ? 1 : variant == 3 ? 0 : en[i];
            if (want && paused) { glResumeTransformFeedback(); paused = 0; }
            if (!want && !paused) { glPauseTransformFeedback(); paused = 1; }
            glDrawArrays(GL_TRIANGLES, off, cnt[i]); off += cnt[i];
        }
        if (paused) glResumeTransformFeedback();
        glEndTransformFeedback(); (void)started;
        if (variant != 4) glEndQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN);
    } else {
        for (int i = 0; i < calls; i++) { glDrawArrays(GL_TRIANGLES, off, cnt[i]); off += cnt[i]; }
    }
    static unsigned char on[256 * 256 * 4], offi[256 * 256 * 4];
    glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, 0);
    glReadPixels(vx, vy, vw, vh, GL_RGBA, GL_UNSIGNED_BYTE, on);
    glClear(GL_COLOR_BUFFER_BIT); off = 0;
    for (int i = 0; i < calls; i++) { glDrawArrays(GL_TRIANGLES, off, cnt[i]); off += cnt[i]; }
    glReadPixels(vx, vy, vw, vh, GL_RGBA, GL_UNSIGNED_BYTE, offi);
    int bad = 0; for (int i = 0; i < vw * vh; i++) if (memcmp(on + i * 4, offi + i * 4, 4)) { if (bad++ < 4) printf("pixel %d,%d on=%u,%u,%u,%u off=%u,%u,%u,%u\n", i % vw, i / vw, on[i*4], on[i*4+1], on[i*4+2], on[i*4+3], offi[i*4], offi[i*4+1], offi[i*4+2], offi[i*4+3]); }
    printf("%d differing pixels\n", bad);
    return bad != 0;
}
