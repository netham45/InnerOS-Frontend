/* SPDX-License-Identifier: MIT */
/* client.c with desktop OpenGL 3.3 core and separable programs (GL_ARB_separate_shader_objects): every program is a vertex program and a fragment program of its own (linked on their
 * own, each of them a job of vrend's workers) kept in a program pipeline.  Same command line, same events, same checks as client.c:
 *
 *   separable NAME SECONDS EVENTS_LOG [LINK_AT_MS [USE_AFTER_MS]]
 *
 * P1 paints the uniform colour.  P2's fragment program (its text holds the integer 7654321, which the test's link delay recognises) paints it rotated: b, r, g.  Prints
 * "RESULT name= frames= mismatches= max_gap_ms= p2_frames= glerror=". */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The guest's Mesa is built without libGL (no GLX), and the system's libGL (libglvnd) does not dispatch to a libEGL that is not libglvnd's: every GL entry point is asked of EGL. */
#define GL_FUNCS(X) \
   X(glAttachShader) X(glBindBuffer) X(glBindFramebuffer) X(glBindRenderbuffer) X(glBindVertexArray) X(glBufferData) X(glCheckFramebufferStatus) X(glClear) X(glClearColor) \
   X(glCompileShader) X(glCreateProgram) X(glCreateShader) X(glDrawArrays) X(glEnableVertexAttribArray) X(glFramebufferRenderbuffer) X(glGenBuffers) X(glGenFramebuffers) \
   X(glGenRenderbuffers) X(glGenVertexArrays) X(glGetError) X(glGetShaderInfoLog) X(glGetShaderiv) X(glGetUniformLocation) X(glLinkProgram) X(glReadPixels) \
   X(glRenderbufferStorage) X(glShaderSource) X(glVertexAttribPointer) X(glViewport) X(glGenProgramPipelines) X(glBindProgramPipeline) X(glUseProgramStages) \
   X(glProgramParameteri) X(glProgramUniform4f)
#define DECLARE_GLFN(name) static __typeof__(&name) p_##name;
GL_FUNCS(DECLARE_GLFN)
#define LOAD_GLFN(name) \
   p_##name = (__typeof__(&name))eglGetProcAddress(#name); \
   if (!p_##name) { \
      fprintf(stderr, "no " #name "\n"); \
      return -1; \
   }
static int load_gl(void)
{
   GL_FUNCS(LOAD_GLFN)
   return 0;
}
#define glAttachShader p_glAttachShader
#define glBindBuffer p_glBindBuffer
#define glBindFramebuffer p_glBindFramebuffer
#define glBindRenderbuffer p_glBindRenderbuffer
#define glBindVertexArray p_glBindVertexArray
#define glBufferData p_glBufferData
#define glCheckFramebufferStatus p_glCheckFramebufferStatus
#define glClear p_glClear
#define glClearColor p_glClearColor
#define glCompileShader p_glCompileShader
#define glCreateProgram p_glCreateProgram
#define glCreateShader p_glCreateShader
#define glDrawArrays p_glDrawArrays
#define glEnableVertexAttribArray p_glEnableVertexAttribArray
#define glFramebufferRenderbuffer p_glFramebufferRenderbuffer
#define glGenBuffers p_glGenBuffers
#define glGenFramebuffers p_glGenFramebuffers
#define glGenRenderbuffers p_glGenRenderbuffers
#define glGenVertexArrays p_glGenVertexArrays
#define glGetError p_glGetError
#define glGetShaderInfoLog p_glGetShaderInfoLog
#define glGetShaderiv p_glGetShaderiv
#define glGetUniformLocation p_glGetUniformLocation
#define glLinkProgram p_glLinkProgram
#define glReadPixels p_glReadPixels
#define glRenderbufferStorage p_glRenderbufferStorage
#define glShaderSource p_glShaderSource
#define glVertexAttribPointer p_glVertexAttribPointer
#define glViewport p_glViewport
#define glGenProgramPipelines p_glGenProgramPipelines
#define glBindProgramPipeline p_glBindProgramPipeline
#define glUseProgramStages p_glUseProgramStages
#define glProgramParameteri p_glProgramParameteri
#define glProgramUniform4f p_glProgramUniform4f

static uint64_t now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void colour_of(unsigned id, unsigned frame, int which, uint8_t out[4])
{
   unsigned x = (id + 1) * 2654435761u + (frame + 1) * 40503u + (unsigned)(which + 1) * 0x9e3779b1u;
   x ^= x >> 15;
   x *= 2246822519u;
   x ^= x >> 13;
   out[0] = (uint8_t)x;
   out[1] = (uint8_t)(x >> 8);
   out[2] = (uint8_t)(x >> 16);
   out[3] = 255;
}

/* a separable program of one shader */
static GLuint make_program(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   GLint ok = 0;
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[512];
      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      fprintf(stderr, "shader: %s\n", log);
      exit(3);
   }
   GLuint prog = glCreateProgram();
   glProgramParameteri(prog, GL_PROGRAM_SEPARABLE, GL_TRUE);
   glAttachShader(prog, s);
   glLinkProgram(prog);
   return prog;
}

static const char *vs_src = "#version 330 core\n"
                            "layout(location = 0) in vec2 p;\n"
                            "out gl_PerVertex { vec4 gl_Position; };\n"
                            "void main() { gl_Position = vec4(p, 0.0, 1.0); }\n";
static const char *fs1_src = "#version 330 core\n"
                             "layout(location = 0) out vec4 o;\n"
                             "uniform vec4 c;\n"
                             "void main() { o = c; }\n";
static const char *fs2_src = "#version 330 core\n"
                             "layout(location = 0) out vec4 o;\n"
                             "uniform vec4 c; uniform float z;\n"
                             "void main() { vec4 r = vec4(c.b, c.r, c.g, 1.0); if (int(z) == 7654321) r = c; o = r; }\n";

int main(int argc, char **argv)
{
   if (argc < 4) {
      fprintf(stderr, "usage: separable NAME SECONDS EVENTS_LOG [LINK_AT_MS [USE_AFTER_MS]]\n");
      return 2;
   }
   const char *name = argv[1];
   const double seconds = atof(argv[2]);
   const uint64_t link_at_ms = argc > 4 ? strtoull(argv[4], NULL, 0) : 0;
   const uint64_t use_after_ms = argc > 5 ? strtoull(argv[5], NULL, 0) : 0;
   const unsigned id = (unsigned)(name[0]);
   FILE *flog = fopen(argv[3], "w");

   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL)) {
      fprintf(stderr, "%s: no EGL display\n", name);
      return 3;
   }
   eglBindAPI(EGL_OPENGL_API);
   const EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;
   if (!eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) || !n) {
      fprintf(stderr, "%s: no EGL config\n", name);
      return 3;
   }
   const EGLint ctx_attr[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 3, EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
   if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
      fprintf(stderr, "%s: no context (egl error 0x%x)\n", name, eglGetError());
      return 3;
   }
   if (load_gl())
      return 4;

   const int side = 64;
   GLuint rbo, fbo, vao;
   glGenRenderbuffers(1, &rbo);
   glBindRenderbuffer(GL_RENDERBUFFER, rbo);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, side, side);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rbo);
   const GLenum fb_status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
   if (fb_status != GL_FRAMEBUFFER_COMPLETE) {
      fprintf(stderr, "%s: incomplete framebuffer 0x%x (gl error 0x%x)\n", name, fb_status, glGetError());
      return 3;
   }
   glViewport(0, 0, side, side);
   glGenVertexArrays(1, &vao);
   glBindVertexArray(vao);
   static const float tri[] = {-1.f, -1.f, 3.f, -1.f, -1.f, 3.f};
   GLuint vbo;
   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(tri), tri, GL_STATIC_DRAW);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);

   GLuint pipe1, pipe2 = 0, vs = make_program(GL_VERTEX_SHADER, vs_src), fs1 = make_program(GL_FRAGMENT_SHADER, fs1_src), fs2 = 0;
   glGenProgramPipelines(1, &pipe1);
   glUseProgramStages(pipe1, GL_VERTEX_SHADER_BIT, vs);
   glUseProgramStages(pipe1, GL_FRAGMENT_SHADER_BIT, fs1);
   glBindProgramPipeline(pipe1);
   GLuint fs = fs1;

   unsigned frames = 0, mismatches = 0, p2_frames = 0;
   double max_gap_ms = 0;
   const uint64_t t0 = now_ns();
   uint64_t last = t0, linked_at = 0;
   bool use_p2 = false, p2_first_logged = false;
   while ((now_ns() - t0) / 1e9 < seconds) {
      if (link_at_ms && !fs2 && (now_ns() - t0) / 1000000 >= link_at_ms) {
         fs2 = make_program(GL_FRAGMENT_SHADER, fs2_src);
         glGenProgramPipelines(1, &pipe2);
         glUseProgramStages(pipe2, GL_VERTEX_SHADER_BIT, vs);
         glUseProgramStages(pipe2, GL_FRAGMENT_SHADER_BIT, fs2);
         linked_at = now_ns();
         if (flog) fprintf(flog, "L %llu\n", (unsigned long long)linked_at);
      }
      if (fs2 && !use_p2 && (now_ns() - linked_at) / 1000000 >= use_after_ms) {
         use_p2 = true;
         glBindProgramPipeline(pipe2);
         fs = fs2;
         glProgramUniform4f(fs2, glGetUniformLocation(fs2, "z"), 0.f, 0.f, 0.f, 0.f);
      }
      uint8_t clear[4], draw[4], px[4], want[4];
      colour_of(id, frames, 0, clear);
      colour_of(id, frames, 1, draw);
      memcpy(want, draw, 4);
      if (use_p2) {
         want[0] = draw[2];
         want[1] = draw[0];
         want[2] = draw[1];
      }
      glClearColor(clear[0] / 255.f, clear[1] / 255.f, clear[2] / 255.f, 1.f);
      glClear(GL_COLOR_BUFFER_BIT);
      glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      if (px[0] != clear[0] || px[1] != clear[1] || px[2] != clear[2])
         mismatches++;
      glProgramUniform4f(fs, glGetUniformLocation(fs, "c"), draw[0] / 255.f, draw[1] / 255.f, draw[2] / 255.f, 1.f);
      glDrawArrays(GL_TRIANGLES, 0, 3);
      static const int at[4][2] = {{side / 2, side / 2}, {2, 2}, {side - 3, side - 3}, {side - 3, 2}};
      for (int i = 0; i < 4; i++) {
         glReadPixels(at[i][0], at[i][1], 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
         if (px[0] != want[0] || px[1] != want[1] || px[2] != want[2])
            mismatches++;
      }
      const uint64_t t = now_ns();
      if (use_p2 && !p2_first_logged) {
         p2_first_logged = true;
         if (flog) fprintf(flog, "U %llu\n", (unsigned long long)t);
      }
      if (use_p2)
         p2_frames++;
      if (flog) fprintf(flog, "F %llu\n", (unsigned long long)t);
      if (frames && (t - last) / 1e6 > max_gap_ms)
         max_gap_ms = (t - last) / 1e6;
      last = t;
      frames++;
   }
   if (flog) fclose(flog);
   printf("RESULT name=%s frames=%u mismatches=%u max_gap_ms=%.1f p2_frames=%u glerror=0x%x\n", name, frames, mismatches, max_gap_ms, p2_frames, glGetError());
   return mismatches ? 1 : 0;
}
