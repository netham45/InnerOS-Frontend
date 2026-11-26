/* Game-shaped GL loads for the gpud host rig (conformance/drawgrowth.py): many draws per submit with state changes between them, the shape
 * of the console sessions whose compositor map grew ~200 bytes per draw (R45 Firefox anim.html, Half-Life on the R45b installer).
 *
 *   drawstorm MODE FRAMES [DRAWS_PER_FRAME] [flags]
 *
 * MODE  hl   desktop GL compatibility profile, immediate mode (glBegin/glEnd fans), fixed function: texture switches, glColor, alpha test and
 *            blend toggles, texenv and fog changes (GoldSrc's renderer: one SUBMIT_CMD2 carries hundreds of these draws)
 *       wr   GL 3.3 core, WebRender-like: 6 programs, per draw a program/texture switch, 3 uniform vec4s and a 256-byte instance upload
 *            (glBufferSubData into a ring), instanced quads
 *       var  shader-variant storm: every frame draws with a fixed-function state combination it has not used before (texenv combine
 *            modes x fog x alpha test x lighting x texgen) and links one new GLSL program, then deletes the program
 *       keep shader-set growth: every frame links one new distinct GLSL program of game-like size, draws with it and keeps it (what
 *            long-lived guest applications do; R53: ~7,900 linked programs alive in the console's gpud)
 *       cycle 600 such programs kept and drawn with in turn, frame after frame (a shader set larger than a server-side program cap)
 * flags 'p' pause on stdin: prints "drawstorm ready", "drawstorm marked" (after the warm-up = the first FRAMES/4 frames) and
 *       "drawstorm loaded", each time waiting for a line (so a harness samples the server between phases)
 * One glFlush per frame (= one SUBMIT_CMD2 + fence). Prints "drawstorm done frames=F draws=D". */
#define EGL_EGLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NTEX 48

static void wait_line(const char *what)
{
    printf("drawstorm %s\n", what);
    fflush(stdout);
    char line[32];
    if (!fgets(line, sizeof line, stdin))
        exit(2);
}

static GLuint program(const char *vs, const char *fs)
{
    GLuint v = glCreateShader(GL_VERTEX_SHADER), f = glCreateShader(GL_FRAGMENT_SHADER), p = glCreateProgram();
    glShaderSource(v, 1, &vs, NULL);
    glCompileShader(v);
    glShaderSource(f, 1, &fs, NULL);
    glCompileShader(f);
    glAttachShader(p, v);
    glAttachShader(p, f);
    glBindAttribLocation(p, 0, "p");
    glBindAttribLocation(p, 1, "inst");
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetProgramInfoLog(p, sizeof log, NULL, log);
        fprintf(stderr, "link: %s\n", log);
        exit(3);
    }
    glDeleteShader(v);
    glDeleteShader(f);
    return p;
}

static void textures(GLuint *tex)
{
    glGenTextures(NTEX, tex);
    unsigned char px[32 * 32 * 4];
    for (int i = 0; i < NTEX; i++) {
        for (int k = 0; k < (int)sizeof px; k++)
            px[k] = (unsigned char)(k * 7 + i * 31);
        glBindTexture(GL_TEXTURE_2D, tex[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, i & 1 ? GL_LINEAR : GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    }
}

static void frame_hl(const GLuint *tex, int f, int draws)
{
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_TEXTURE_2D);
    for (int d = 0; d < draws; d++) {
        glBindTexture(GL_TEXTURE_2D, tex[(d * 5 + f) % NTEX]);
        if (d % 7 == 0) {
            if ((d / 7) & 1) { glEnable(GL_ALPHA_TEST); glAlphaFunc(GL_GREATER, 0.25f); } else glDisable(GL_ALPHA_TEST);
        }
        if (d % 11 == 0) {
            if ((d / 11) & 1) { glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, (d / 11) & 2 ? GL_ONE : GL_ONE_MINUS_SRC_ALPHA); } else glDisable(GL_BLEND);
        }
        if (d % 13 == 0)
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, (d / 13) & 1 ? GL_REPLACE : GL_MODULATE);
        if (d % 17 == 0) {
            if ((d / 17) & 1) glEnable(GL_FOG); else glDisable(GL_FOG);
        }
        glColor4f((d % 5) * 0.2f, (d % 3) * 0.3f, 1.0f, 0.8f);
        const float x = ((d * 37) % 200) / 100.0f - 1.0f, y = ((d * 53 + f) % 200) / 100.0f - 1.0f, s = 0.05f + (d % 4) * 0.01f;
        glBegin(GL_TRIANGLE_FAN);
        const int n = 4 + d % 5;
        for (int k = 0; k < n; k++) {
            const float a = (float)k / (float)n * 6.2831853f;
            const float c = cosf(a), sn = sinf(a);
            glTexCoord2f(c * 0.5f + 0.5f, sn * 0.5f + 0.5f);
            glVertex3f(x + c * s, y + sn * s, (d % 9) * 0.1f - 0.4f);
        }
        glEnd();
    }
    glFlush();
}

struct wr {
    GLuint prog[6], vao, quad, inst;
    GLint u[6][3];
    unsigned ring;
};

static void wr_init(struct wr *w)
{
    static const char *vs = "#version 330\nlayout(location=0) in vec2 p; layout(location=1) in vec4 inst; uniform vec4 u0; out vec2 uv; out vec4 tint;\n"
                            "void main(){ uv = p; tint = inst * u0; gl_Position = vec4(p * inst.zw + inst.xy, 0.0, 1.0); }\n";
    for (int i = 0; i < 6; i++) {
        char fs[512];
        snprintf(fs, sizeof fs, "#version 330\nuniform sampler2D t; uniform vec4 u1; uniform vec4 u2; in vec2 uv; in vec4 tint; out vec4 o;\n"
                 "void main(){ vec4 c = texture(t, uv * u2.xy + u2.zw) * tint; o = c * u1 + vec4(%d.0 / 16.0); }\n", i);
        w->prog[i] = program(vs, fs);
        w->u[i][0] = glGetUniformLocation(w->prog[i], "u0");
        w->u[i][1] = glGetUniformLocation(w->prog[i], "u1");
        w->u[i][2] = glGetUniformLocation(w->prog[i], "u2");
    }
    static const float quad[] = { 0, 0, 1, 0, 0, 1, 1, 1 };
    glGenVertexArrays(1, &w->vao);
    glBindVertexArray(w->vao);
    glGenBuffers(1, &w->quad);
    glBindBuffer(GL_ARRAY_BUFFER, w->quad);
    glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, NULL);
    glEnableVertexAttribArray(0);
    glGenBuffers(1, &w->inst);
    glBindBuffer(GL_ARRAY_BUFFER, w->inst);
    glBufferData(GL_ARRAY_BUFFER, 1 << 20, NULL, GL_DYNAMIC_DRAW);
    glEnableVertexAttribArray(1);
    glVertexAttribDivisor(1, 1);
    w->ring = 0;
}

static void frame_wr(struct wr *w, const GLuint *tex, int f, int draws)
{
    glClear(GL_COLOR_BUFFER_BIT);
    glBindVertexArray(w->vao);
    glBindBuffer(GL_ARRAY_BUFFER, w->inst);
    for (int d = 0; d < draws; d++) {
        const int p = (d + f) % 6;
        glUseProgram(w->prog[p]);
        glBindTexture(GL_TEXTURE_2D, tex[(d * 3 + f) % NTEX]);
        glUniform4f(w->u[p][0], 1, 0.5f + (d % 3) * 0.1f, 1, 1);
        glUniform4f(w->u[p][1], 1, 1, (d % 7) * 0.1f, 1);
        glUniform4f(w->u[p][2], 1, 1, (d % 5) * 0.01f, 0);
        float data[64];
        for (int k = 0; k < 16; k++) {
            data[k * 4 + 0] = ((d * 13 + k * 7) % 200) / 100.0f - 1.0f;
            data[k * 4 + 1] = ((d * 17 + k * 11 + f) % 200) / 100.0f - 1.0f;
            data[k * 4 + 2] = 0.02f;
            data[k * 4 + 3] = 0.02f;
        }
        if (w->ring + sizeof data > (1u << 20))
            w->ring = 0;
        glBufferSubData(GL_ARRAY_BUFFER, w->ring, sizeof data, data);
        glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 16, (void *)(uintptr_t)w->ring);
        w->ring += sizeof data;
        if (d % 9 == 0) {
            if ((d / 9) & 1) { glEnable(GL_BLEND); glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA); } else glDisable(GL_BLEND);
        }
        glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, 16);
    }
    glFlush();
}

/* var: frame f uses fixed-function combination f (texenv combine x fog mode x alpha func x lighting x texgen = 4*3*4*2*2 = 192 combos, then they
 * repeat) and one fresh GLSL program that is deleted after use */
static void frame_var(const GLuint *tex, int f, int draws)
{
    static const GLenum combine[] = { GL_MODULATE, GL_ADD, GL_INTERPOLATE, GL_SUBTRACT };
    static const GLenum fogmode[] = { GL_LINEAR, GL_EXP, GL_EXP2 };
    static const GLenum alpha[] = { GL_GREATER, GL_LESS, GL_EQUAL, GL_NOTEQUAL };
    int c = f % 192;
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glUseProgram(0);
    glEnable(GL_TEXTURE_2D);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
    glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, combine[c % 4]);
    c /= 4;
    glEnable(GL_FOG);
    glFogi(GL_FOG_MODE, fogmode[c % 3]);
    c /= 3;
    glEnable(GL_ALPHA_TEST);
    glAlphaFunc(alpha[c % 4], 0.5f);
    c /= 4;
    if (c & 1) { glEnable(GL_LIGHTING); glEnable(GL_LIGHT0); } else glDisable(GL_LIGHTING);
    if (c & 2) { glEnable(GL_TEXTURE_GEN_S); glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR); } else glDisable(GL_TEXTURE_GEN_S);
    for (int d = 0; d < draws; d++) {
        glBindTexture(GL_TEXTURE_2D, tex[(d + f) % NTEX]);
        glBegin(GL_TRIANGLES);
        glNormal3f(0, 0, 1);
        glTexCoord2f(0, 0); glVertex3f(-0.5f, -0.5f, 0);
        glTexCoord2f(1, 0); glVertex3f(0.5f, -0.5f, 0);
        glTexCoord2f(0, 1); glVertex3f(0, 0.5f, 0);
        glEnd();
    }
    glDisable(GL_LIGHTING);
    glDisable(GL_TEXTURE_GEN_S);
    char fs[256];
    snprintf(fs, sizeof fs, "#version 120\nuniform sampler2D t; void main(){ gl_FragColor = texture2D(t, gl_TexCoord[0].xy) * %d.0 / 4096.0; }\n", f);
    GLuint p = program("#version 120\nvoid main(){ gl_TexCoord[0] = gl_MultiTexCoord0; gl_Position = ftransform(); }\n", fs);
    glUseProgram(p);
    glBegin(GL_TRIANGLES);
    glVertex3f(-0.5f, -0.5f, 0); glVertex3f(0.5f, -0.5f, 0); glVertex3f(0, 0.5f, 0);
    glEnd();
    glUseProgram(0);
    glDeleteProgram(p);
    glFlush();
}

/* keep: frame f links one new GLSL program (distinct sources: an application's material/effect set) of game-like size, draws DRAWS
 * triangles with it and KEEPS it, as long-lived guest applications do (KWin, Plasma, a browser, a game's shader set): the server's linked
 * programs accumulate one per frame.  Programs are deleted only when the context ends. */
static GLuint keep_program(int f)
{
    char vs[2048], fs[4096];
    snprintf(vs, sizeof vs,
             "#version 120\n"
             "uniform mat4 mvp; uniform vec4 tint[4]; uniform float k%d;\n"
             "varying vec4 c; varying vec2 uv0; varying vec2 uv1; varying vec3 n; varying vec4 fogv; varying float depth;\n"
             "void main(){ vec4 p = mvp * gl_Vertex; gl_Position = p; uv0 = gl_MultiTexCoord0.xy * %d.0; uv1 = gl_MultiTexCoord0.yx + tint[%d].xy;\n"
             "  n = normalize(gl_NormalMatrix * gl_Normal); c = gl_Color * tint[0] + tint[1] * k%d; fogv = tint[2] * p.z; depth = p.z / p.w; }\n",
             f, 1 + f % 7, f % 4, f);
    int o = snprintf(fs, sizeof fs,
                     "#version 120\n"
                     "uniform sampler2D t0; uniform sampler2D t1; uniform sampler2D t2; uniform vec4 light[8]; uniform float g%d;\n"
                     "varying vec4 c; varying vec2 uv0; varying vec2 uv1; varying vec3 n; varying vec4 fogv; varying float depth;\n"
                     "vec3 shade(vec3 nn, int i){ vec3 l = normalize(light[i].xyz - nn); return max(dot(nn, l), 0.0) * light[i].w * vec3(1.0, 0.9, 0.8); }\n"
                     "void main(){ vec4 a = texture2D(t0, uv0); vec4 b = texture2D(t1, uv1); vec4 d = texture2D(t2, uv0 + uv1 * 0.5);\n"
                     "  vec3 acc = vec3(0.0);\n", f);
    for (int i = 0; i < 8; i++)
        o += snprintf(fs + o, sizeof fs - o, "  acc += shade(n, %d) * (a.rgb + %d.0 * b.rgb / 16.0);\n", i, (f + i) % 13);
    snprintf(fs + o, sizeof fs - o,
             "  vec4 r = vec4(acc, a.a) * c + d * g%d; r.rgb = mix(r.rgb, fogv.rgb, clamp(depth, 0.0, 1.0));\n"
             "  if (r.a < 0.%d) discard; gl_FragColor = r; }\n", f, 1 + f % 9);
    return program(vs, fs);
}

static void draw_with(GLuint p, const GLuint *tex, int f, int draws)
{
    glUseProgram(p);
    glUniform1i(glGetUniformLocation(p, "t0"), 0);
    glBindTexture(GL_TEXTURE_2D, tex[f % NTEX]);
    glBegin(GL_TRIANGLES);
    for (int d = 0; d < draws; d++) {
        glNormal3f(0, 0, 1);
        glTexCoord2f(0, 0); glVertex3f(-0.5f, -0.5f, 0);
        glTexCoord2f(1, 0); glVertex3f(0.5f, -0.5f, 0);
        glTexCoord2f(0, 1); glVertex3f(0, 0.5f, 0);
    }
    glEnd();
    glUseProgram(0);
    glFlush();
}

static void frame_keep(const GLuint *tex, int f, int draws)
{
    draw_with(keep_program(f), tex, f, draws);
}

/* cycle: the first CYCLE_N frames link and keep one program each (as keep), every later frame draws with program f % CYCLE_N again: a
 * shader set larger than a server-side program cap is drawn with over and over, so evicted programs are linked again.  Every draw sets
 * the program's uniforms, clears and reads the centre pixel back; a program must give the same pixel each time it is drawn with (and
 * programs differ from each other), else exit 4 with "drawstorm pixel mismatch". */
#define CYCLE_N 600
static void frame_cycle(const GLuint *tex, int f, int draws)
{
    static GLuint progs[CYCLE_N];
    static unsigned char seen[CYCLE_N][4];
    static int distinct = 0;
    const int i = f % CYCLE_N;
    if (!progs[i])
        progs[i] = keep_program(i);
    const GLuint p = progs[i];
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glUseProgram(p);
    static const float one[16] = { 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 };
    static const float lights[32] = { 0, 0, 1, 1, 0, 1, 0, 0.5f, 1, 0, 0, 0.25f, 0, 0, 1, 1, 0, 1, 0, 0.5f, 1, 0, 0, 0.25f, 0, 0, 1, 1, 0, 1, 0, 0.5f };
    char name[16];
    glUniform4fv(glGetUniformLocation(p, "tint"), 4, one);
    glUniform4fv(glGetUniformLocation(p, "light"), 8, lights);
    snprintf(name, sizeof name, "k%d", i);
    glUniform1f(glGetUniformLocation(p, name), 0.25f);
    snprintf(name, sizeof name, "g%d", i);
    glUniform1f(glGetUniformLocation(p, name), 0.5f);
    glUseProgram(0);
    draw_with(p, tex, i, draws);
    unsigned char px[4];
    glReadPixels(320, 240, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    if (f < CYCLE_N) {
        memcpy(seen[i], px, 4);
        if (i && memcmp(seen[i], seen[i - 1], 4))
            distinct++;
    } else if (memcmp(seen[i], px, 4)) {
        fprintf(stderr, "drawstorm pixel mismatch frame=%d program=%d first=%02x%02x%02x%02x now=%02x%02x%02x%02x\n", f, i, seen[i][0],
                seen[i][1], seen[i][2], seen[i][3], px[0], px[1], px[2], px[3]);
        exit(4);
    } else if (f == CYCLE_N && distinct < CYCLE_N / 4) {
        fprintf(stderr, "drawstorm pixel check degenerate: %d of %d programs differ from their predecessor\n", distinct, CYCLE_N);
        exit(4);
    }
}

int main(int argc, char **argv)
{
    if (argc < 3)
        return 64;
    const char *mode = argv[1];
    const int frames = atoi(argv[2]), draws = argc > 3 ? atoi(argv[3]) : 600;
    const int pause = argc > 4 && strchr(argv[4], 'p');
    const int core = !strcmp(mode, "wr");
    PFNEGLGETPLATFORMDISPLAYEXTPROC gd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = gd ? gd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL) : eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(dpy, NULL, NULL))
        return 2;
    eglBindAPI(EGL_OPENGL_API);
    EGLint ca[] = { EGL_SURFACE_TYPE, 0, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE };
    EGLConfig cfg;
    EGLint nc = 0;
    eglChooseConfig(dpy, ca, &cfg, 1, &nc);
    EGLint core_attr[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 3, EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE };
    EGLint compat_attr[] = { EGL_CONTEXT_MAJOR_VERSION, 2, EGL_CONTEXT_MINOR_VERSION, 1, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, nc ? cfg : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, core ? core_attr : compat_attr);
    if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
        fprintf(stderr, "no GL context 0x%x\n", eglGetError());
        return 3;
    }
    GLuint rt, depth, fbo;
    glGenTextures(1, &rt);
    glBindTexture(GL_TEXTURE_2D, rt);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 640, 480, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenRenderbuffers(1, &depth);
    glBindRenderbuffer(GL_RENDERBUFFER, depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, 640, 480);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
    glViewport(0, 0, 640, 480);
    GLuint tex[NTEX];
    textures(tex);
    struct wr w;
    if (core)
        wr_init(&w);
    else
        glEnable(GL_DEPTH_TEST);
    if (pause)
        wait_line("ready");
    else
        printf("drawstorm renderer=%s version=%s\n", (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION));
    const int mark = frames / 4;
    long total = 0;
    for (int f = 0; f < frames; f++) {
        if (pause && f == mark) {
            glFinish();
            wait_line("marked");
        }
        if (!strcmp(mode, "hl"))
            frame_hl(tex, f, draws);
        else if (core)
            frame_wr(&w, tex, f, draws);
        else if (!strcmp(mode, "keep"))
            frame_keep(tex, f, draws);
        else if (!strcmp(mode, "cycle"))
            frame_cycle(tex, f, draws);
        else
            frame_var(tex, f, draws);
        total += draws;
    }
    glFinish();
    if (pause)
        wait_line("loaded");
    printf("drawstorm done frames=%d draws=%ld\n", frames, total);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(dpy, ctx);
    eglTerminate(dpy);
    return 0;
}
