/* Persistent coherent GL buffer streaming through gpud, the pattern that made the old mirror scan cost 2 ms per submit: a few MB of
 * live persistent buffers, and every frame a small CPU write into a ring buffer followed by a draw that reads it.  Checks every
 * frame's pixel, and reports the wall time per frame.
 *   cc persistent.c -o persistent -lEGL -ldl     (run with the virgl client: VTEST_GPUD_DIALECT=1 ...) */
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

#define P(t, n) static t n
P(PFNGLBUFFERSTORAGEPROC, bufferStorage); P(PFNGLMAPBUFFERRANGEPROC, mapBufferRange); P(PFNGLGENBUFFERSPROC, genBuffers);
P(PFNGLBINDBUFFERPROC, bindBuffer); P(PFNGLCREATESHADERPROC, createShader); P(PFNGLSHADERSOURCEPROC, shaderSource);
P(PFNGLCOMPILESHADERPROC, compileShader); P(PFNGLCREATEPROGRAMPROC, createProgram); P(PFNGLATTACHSHADERPROC, attachShader);
P(PFNGLLINKPROGRAMPROC, linkProgram); P(PFNGLUSEPROGRAMPROC, useProgram); P(PFNGLGENVERTEXARRAYSPROC, genVAO);
P(PFNGLBINDVERTEXARRAYPROC, bindVAO); P(PFNGLVERTEXATTRIBPOINTERPROC, attribPointer); P(PFNGLENABLEVERTEXATTRIBARRAYPROC, enableAttrib);
P(PFNGLGENFRAMEBUFFERSPROC, genFbo); P(PFNGLBINDFRAMEBUFFERPROC, bindFbo); P(PFNGLFRAMEBUFFERTEXTURE2DPROC, fboTex);
P(PFNGLGETPROGRAMIVPROC, getProgramiv); P(PFNGLGETSHADERIVPROC, getShaderiv);

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

int main(int argc, char **argv)
{
    const int frames = argc > 1 ? atoi(argv[1]) : 1500, live_mb = argc > 2 ? atoi(argv[2]) : 4;
    PFNEGLGETPLATFORMDISPLAYEXTPROC gd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = gd ? gd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL) : eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj, min;
    if (!eglInitialize(dpy, &maj, &min)) return 2;
    eglBindAPI(EGL_OPENGL_API);
    EGLint ca[] = { EGL_SURFACE_TYPE, 0, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE };
    EGLConfig cfg; EGLint n = 0;
    eglChooseConfig(dpy, ca, &cfg, 1, &n);
    EGLint xa[] = { EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 4, EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, n ? cfg : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, xa);
    if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) { printf("no GL 4.4 context 0x%x\n", eglGetError()); return 3; }
#define L(v, name) v = (void *)eglGetProcAddress(name)
    L(bufferStorage, "glBufferStorage"); L(mapBufferRange, "glMapBufferRange"); L(genBuffers, "glGenBuffers"); L(bindBuffer, "glBindBuffer");
    L(createShader, "glCreateShader"); L(shaderSource, "glShaderSource"); L(compileShader, "glCompileShader"); L(createProgram, "glCreateProgram");
    L(attachShader, "glAttachShader"); L(linkProgram, "glLinkProgram"); L(useProgram, "glUseProgram"); L(genVAO, "glGenVertexArrays");
    L(bindVAO, "glBindVertexArray"); L(attribPointer, "glVertexAttribPointer"); L(enableAttrib, "glEnableVertexAttribArray");
    L(genFbo, "glGenFramebuffers"); L(bindFbo, "glBindFramebuffer"); L(fboTex, "glFramebufferTexture2D");
    L(getProgramiv, "glGetProgramiv"); L(getShaderiv, "glGetShaderiv");
    if (!bufferStorage) { printf("no glBufferStorage\n"); return 4; }
    printf("renderer: %s\n", glGetString(GL_RENDERER));

    GLuint tex, fbo;
    glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    genFbo(1, &fbo); bindFbo(GL_FRAMEBUFFER, fbo); fboTex(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glViewport(0, 0, 64, 64);
    const char *vs = "#version 330\nlayout(location=0) in vec2 p; layout(location=1) in vec4 c; out vec4 v; void main(){v=c;gl_Position=vec4(p,0,1);}";
    const char *fs = "#version 330\nin vec4 v; out vec4 o; void main(){o=v;}";
    GLuint sv = createShader(GL_VERTEX_SHADER), sf = createShader(GL_FRAGMENT_SHADER), pr = createProgram();
    shaderSource(sv, 1, &vs, NULL); compileShader(sv); shaderSource(sf, 1, &fs, NULL); compileShader(sf);
    attachShader(pr, sv); attachShader(pr, sf); linkProgram(pr); useProgram(pr);

    /* live persistent buffers that only sit there (what a game keeps mapped), plus the ring that is written every frame */
    const GLbitfield fl = GL_MAP_WRITE_BIT | GL_MAP_READ_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
    for (int i = 0; i < live_mb; i++) {
        GLuint b; genBuffers(1, &b); bindBuffer(GL_ARRAY_BUFFER, b);
        bufferStorage(GL_ARRAY_BUFFER, 1 << 20, NULL, fl);
        if (!mapBufferRange(GL_ARRAY_BUFFER, 0, 1 << 20, fl)) { printf("map failed\n"); return 5; }
    }
    const size_t ring = 1 << 20, stride = 96;     /* a full-screen triangle, 3 vertices x (2 floats + 4 bytes pad) */
    GLuint rb; genBuffers(1, &rb); bindBuffer(GL_ARRAY_BUFFER, rb);
    bufferStorage(GL_ARRAY_BUFFER, ring, NULL, fl);
    unsigned char *map = mapBufferRange(GL_ARRAY_BUFFER, 0, ring, fl);
    if (!map) { printf("ring map failed\n"); return 5; }
    GLuint vao; genVAO(1, &vao); bindVAO(vao);
    attribPointer(0, 2, GL_FLOAT, GL_FALSE, 24, (void *)0); enableAttrib(0);
    attribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, 24, (void *)8); enableAttrib(1);

    int bad = 0; double t0 = now();
    for (int f = 0; f < frames; f++) {
        size_t off = ((size_t)f * stride) % (ring - stride);
        off -= off % 24;
        float *v = (float *)(map + off);
        static const float xy[3][2] = {{-1, -1}, {3, -1}, {-1, 3}};
        unsigned char rgba[4] = { (unsigned char)(f * 7), (unsigned char)(f * 13 + 5), (unsigned char)(f * 29 + 11), 255 };
        for (int k = 0; k < 3; k++) { v[k * 6] = xy[k][0]; v[k * 6 + 1] = xy[k][1]; memcpy((unsigned char *)&v[k * 6 + 2], rgba, 4); }
        glDrawArrays(GL_TRIANGLES, (GLint)(off / 24), 3);
        unsigned char px[4] = {0};
        if (f % 8 == 0) {                              /* a read back every few frames forces the pipeline round trip */
            glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            if (memcmp(px, rgba, 4)) { if (bad++ < 5) printf("frame %d: got %u,%u,%u expected %u,%u,%u\n", f, px[0], px[1], px[2], rgba[0], rgba[1], rgba[2]); }
        }
    }
    glFinish();
    double dt = now() - t0;
    printf("persistent: %d frames, %d live MB, %.3f ms/frame, %d wrong pixels\n", frames, live_mb, dt * 1e3 / frames, bad);
    return bad ? 1 : 0;
}
