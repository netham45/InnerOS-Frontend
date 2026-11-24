/* Integer export probe: write the same 32-bit integer pattern to an RGBA32I render target several ways and read it back:
 *   const   the pattern is an immediate in the shader (v_mov_b32 vN, imm)
 *   uniform the pattern is a uniform (SGPR source)
 *   alu     a uniform plus a uniform zero (scalar ALU, SGPR source)
 *   immalu  the pattern is an immediate operand of a vector integer add whose other operand comes from a fragment input (v_add_u32 imm, vN)
 *   ssbo    a fragment shader stores the immediate pattern to a shader storage buffer (no colour export involved)
 *   comp    a compute shader stores the immediate pattern to a shader storage buffer
 * A pattern that comes back as 0 (small positive integers = fp32 denormal bit patterns) where another route survives shows which hardware
 * path treats integers as floats. Prints one line per value; exit 1 on a mismatch.
 *   cc intexport.c -o intexport -lEGL -lGL -ldl */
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

static GLuint program(const char *fs)
{
    static const char *vs = "#version 430 core\nvoid main(){ vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
    GLuint p = glCreateProgram();
    glAttachShader(p, compile(GL_VERTEX_SHADER, vs));
    glAttachShader(p, compile(GL_FRAGMENT_SHADER, fs));
    glLinkProgram(p);
    GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    return ok ? p : 0;
}

static int draw_and_read(GLuint prog, const int32_t u[4], int32_t out[4])
{
    const GLint clear[4] = { 0x55555555, 0x55555555, 0x55555555, 0x55555555 };
    glClearBufferiv(GL_COLOR, 0, clear);
    glUseProgram(prog);
    GLint ul = glGetUniformLocation(prog, "u");
    if (ul >= 0) glUniform4iv(ul, 1, u);
    GLint zl = glGetUniformLocation(prog, "z");
    if (zl >= 0) glUniform1i(zl, 0);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glReadPixels(1, 1, 1, 1, GL_RGBA_INTEGER, GL_INT, out);
    return glGetError() == GL_NO_ERROR;
}


static GLuint compute_program(const char *src)
{
    GLuint p = glCreateProgram();
    glAttachShader(p, compile(GL_COMPUTE_SHADER, src));
    glLinkProgram(p);
    GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    return ok ? p : 0;
}

static int read_ssbo(GLuint buf, int32_t *out)
{
    glMemoryBarrier(GL_ALL_BARRIER_BITS);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf);
    glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 16, out);
    return glGetError() == GL_NO_ERROR;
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

    GLuint vao, rb, fbo;
    glGenVertexArrays(1, &vao); glBindVertexArray(vao);
    glGenRenderbuffers(1, &rb); glBindRenderbuffer(GL_RENDERBUFFER, rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA32I, 4, 4);
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { printf("fbo incomplete\n"); return 4; }
    glViewport(0, 0, 4, 4);

    static const uint32_t values[] = { 0, 1, 2, 16, 32, 1000, 0x7fffff, 0x800000, 0x800001, 0x3f800000, 0x7f800000, 0x7fc00000,
                                       0xffffffe0u, 0xfffffff8u, 0x80000001u, 0x80000000u, 0x12345678 };
    GLuint ssbo;
    glGenBuffers(1, &ssbo);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
    glBufferData(GL_SHADER_STORAGE_BUFFER, 16, NULL, GL_DYNAMIC_READ);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);
    int bad = 0;
    for (unsigned i = 0; i < sizeof values / sizeof values[0]; i++) {
        const int32_t v = (int32_t)values[i];
        char fsa[320], fsd[320], fse[320], csf[320];
        char fsb[] = "#version 430 core\nuniform ivec4 u; out ivec4 o; void main(){ o = u; }\n",
             fsc[] = "#version 430 core\nuniform ivec4 u; uniform int z; out ivec4 o; void main(){ o = u + ivec4(z); }\n";
        snprintf(fsa, sizeof fsa, "#version 430 core\nout ivec4 o; void main(){ o = ivec4(%d, %d, %d, %d); }\n", v, v, v, v);
        snprintf(fsd, sizeof fsd, "#version 430 core\nout ivec4 o; void main(){ int k = int(gl_FragCoord.x) >> 31; o = ivec4(%d + k); }\n", v);
        snprintf(fse, sizeof fse, "#version 430 core\nlayout(std430, binding = 0) buffer B { int d[]; };\nout ivec4 o; void main(){ d[0] = %d; o = ivec4(0); }\n", v);
        snprintf(csf, sizeof csf, "#version 430 core\nlayout(local_size_x = 1) in;\nlayout(std430, binding = 0) buffer B { int d[]; };\nvoid main(){ d[0] = %d; }\n", v);
        const int32_t u[4] = { v, v, v, v };
        int32_t ra[4] = {0}, rb_[4] = {0}, rc[4] = {0}, rd[4] = {0}, re[4] = {0}, rf[4] = {0};
        GLuint pa = program(fsa), pb = program(fsb), pc = program(fsc), pd = program(fsd), pe = program(fse), pf = compute_program(csf);
        if (!pa || !pb || !pc || !pd || !pe || !pf) return 5;
        draw_and_read(pa, u, ra); draw_and_read(pb, u, rb_); draw_and_read(pc, u, rc); draw_and_read(pd, u, rd);
        const int32_t sentinel[4] = { 0x55555555, 0x55555555, 0x55555555, 0x55555555 };
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo); glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 16, sentinel);
        draw_and_read(pe, u, re); read_ssbo(ssbo, re);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo); glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 16, sentinel);
        glUseProgram(pf); glDispatchCompute(1, 1, 1); read_ssbo(ssbo, rf);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        const int a = ra[0] == v && ra[3] == v, b = rb_[0] == v && rb_[3] == v, c = rc[0] == v && rc[3] == v, d = rd[0] == v,
                  e = re[0] == v, f = rf[0] == v;
        printf("0x%08x const=%s(%08x) uniform=%s(%08x) alu=%s(%08x) immalu=%s(%08x) ssbo=%s(%08x) comp=%s(%08x)\n", values[i],
               a ? "ok" : "BAD", (uint32_t)ra[0], b ? "ok" : "BAD", (uint32_t)rb_[0], c ? "ok" : "BAD", (uint32_t)rc[0],
               d ? "ok" : "BAD", (uint32_t)rd[0], e ? "ok" : "BAD", (uint32_t)re[0], f ? "ok" : "BAD", (uint32_t)rf[0]);
        bad += !a + !b + !c + !d + !e + !f;
        glDeleteProgram(pa); glDeleteProgram(pb); glDeleteProgram(pc); glDeleteProgram(pd); glDeleteProgram(pe); glDeleteProgram(pf);
    }
    printf("%s (%d mismatches)\n", bad ? "FAIL" : "PASS", bad);
    return bad ? 1 : 0;
}
