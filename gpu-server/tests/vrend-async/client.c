/* SPDX-License-Identifier: MIT */
/* A GLES2 client for tests/vrend-async (EGL surfaceless, an FBO of RGBA8): draws and checks what it drew, frame after frame, and logs when each frame ended.
 *
 *   client NAME SECONDS EVENTS_LOG [LINK_AT_MS [USE_AFTER_MS]]
 *
 * One frame: clear the FBO to a colour that depends on the client and the frame, draw a triangle covering the whole target with the program P1 (it paints the uniform
 * colour), read four pixels back and compare them with what the frame must have produced.  EVENTS_LOG gets one line per event, CLOCK_MONOTONIC ns: "F t" a finished frame,
 * "L t" the client has just called glLinkProgram on P2, "U t" the first frame drawn with P2 has been read back.
 *
 * With LINK_AT_MS the client, at that time, compiles and links a second program P2 (its fragment shader holds the integer 7654321, which the test's link delay recognises)
 * and goes on drawing with P1.  USE_AFTER_MS later (default 0) it draws with P2 (it paints the uniform colour rotated: b, r, g) and checks that; P2's frames go on to the end.
 * Prints "RESULT name= frames= mismatches= max_gap_ms= p2_frames= glerror=" on exit. */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static GLuint compile(GLenum type, const char *src)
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
   return s;
}

static void colour_of(unsigned id, unsigned frame, int which, uint8_t out[4])
{
   /* the clear and the draw of one frame differ in every channel, and every client and frame has its own */
   unsigned x = (id + 1) * 2654435761u + (frame + 1) * 40503u + (unsigned)(which + 1) * 0x9e3779b1u;
   x ^= x >> 15;
   x *= 2246822519u;
   x ^= x >> 13;
   out[0] = (uint8_t)x;
   out[1] = (uint8_t)(x >> 8);
   out[2] = (uint8_t)(x >> 16);
   out[3] = 255;
}

static const char *vs_src = "attribute vec2 p; void main() { gl_Position = vec4(p, 0.0, 1.0); }";
static const char *fs1_src = "precision highp float; uniform vec4 c; void main() { gl_FragColor = c; }";
/* P2: rotated colour; the comparison against 7654321 is never true (z stays 0) and cannot be folded away */
static const char *fs2_src = "precision highp float; uniform vec4 c; uniform float z;\n"
                             "void main() { vec4 r = vec4(c.b, c.r, c.g, 1.0); if (int(z) == 7654321) r = c; gl_FragColor = r; }";

static GLuint make_program(const char *fs)
{
   GLuint prog = glCreateProgram();
   glAttachShader(prog, compile(GL_VERTEX_SHADER, vs_src));
   glAttachShader(prog, compile(GL_FRAGMENT_SHADER, fs));
   glBindAttribLocation(prog, 0, "p");
   glLinkProgram(prog);
   return prog;
}

int main(int argc, char **argv)
{
   if (argc < 4) {
      fprintf(stderr, "usage: client NAME SECONDS EVENTS_LOG [LINK_AT_MS [USE_AFTER_MS]]\n");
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
   eglBindAPI(EGL_OPENGL_ES_API);
   const EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;
   if (!eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) || !n) {
      fprintf(stderr, "%s: no EGL config\n", name);
      return 3;
   }
   const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
   if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
      fprintf(stderr, "%s: no context (egl error 0x%x)\n", name, eglGetError());
      return 3;
   }

   /* VREND_CLIENT_LINK_ON_PBUFFER=1: P1 is linked with a pbuffer's framebuffer bound, before the FBO: the guest's link-time state is not the draw's (the tests/vrend-async run.py
    * asserts that the program the draw uses is the program the link made all the same) */
   GLuint p1 = 0, p2 = 0;
   if (getenv("VREND_CLIENT_LINK_ON_PBUFFER")) {
      const EGLint pb_attr[] = {EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_NONE};
      EGLSurface pb = eglCreatePbufferSurface(dpy, cfg, pb_attr);
      if (pb == EGL_NO_SURFACE || !eglMakeCurrent(dpy, pb, pb, ctx)) {
         fprintf(stderr, "%s: no pbuffer (egl error 0x%x)\n", name, eglGetError());
         return 3;
      }
      glViewport(0, 0, 64, 64);
      p1 = make_program(fs1_src);
      glUseProgram(p1);
      glClearColor(0.f, 0.f, 0.f, 1.f);
      glClear(GL_COLOR_BUFFER_BIT);
   }
   const int side = 64;
   GLuint tex, fbo;
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, side, side, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      fprintf(stderr, "%s: incomplete framebuffer\n", name);
      return 3;
   }
   glViewport(0, 0, side, side);   /* a context with no surface starts with an empty viewport */
   if (!p1)
      p1 = make_program(fs1_src);
   glUseProgram(p1);
   GLint loc = glGetUniformLocation(p1, "c");
   static const float tri[] = {-1.f, -1.f, 3.f, -1.f, -1.f, 3.f};   /* covers the whole target */
   GLuint vbo;
   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(tri), tri, GL_STATIC_DRAW);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);

   unsigned frames = 0, mismatches = 0, p2_frames = 0;
   double max_gap_ms = 0;
   const uint64_t t0 = now_ns();
   uint64_t last = t0, linked_at = 0;
   bool use_p2 = false, p2_first_logged = false;
   while ((now_ns() - t0) / 1e9 < seconds) {
      if (link_at_ms && !p2 && (now_ns() - t0) / 1000000 >= link_at_ms) {
         p2 = make_program(fs2_src);
         linked_at = now_ns();
         if (flog) fprintf(flog, "L %llu\n", (unsigned long long)linked_at);
      }
      if (p2 && !use_p2 && (now_ns() - linked_at) / 1000000 >= use_after_ms) {
         use_p2 = true;
         glUseProgram(p2);
         loc = glGetUniformLocation(p2, "c");
         const GLint zloc = glGetUniformLocation(p2, "z");
         glUniform1f(zloc, 0.f);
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
      if (px[0] != clear[0] || px[1] != clear[1] || px[2] != clear[2]) {
         if (mismatches < 4)
            fprintf(stderr, "%s: frame %u after the clear: got %u,%u,%u want %u,%u,%u\n", name, frames, px[0], px[1], px[2], clear[0], clear[1], clear[2]);
         mismatches++;
      }
      glUniform4f(loc, draw[0] / 255.f, draw[1] / 255.f, draw[2] / 255.f, 1.f);
      glDrawArrays(GL_TRIANGLES, 0, 3);
      static const int at[4][2] = {{side / 2, side / 2}, {2, 2}, {side - 3, side - 3}, {side - 3, 2}};
      for (int i = 0; i < 4; i++) {
         glReadPixels(at[i][0], at[i][1], 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
         if (px[0] != want[0] || px[1] != want[1] || px[2] != want[2]) {
            if (mismatches < 4)
               fprintf(stderr, "%s: frame %u pixel %d: got %u,%u,%u want %u,%u,%u (clear %u,%u,%u)\n", name, frames, i, px[0], px[1], px[2], want[0], want[1], want[2],
                       clear[0], clear[1], clear[2]);
            mismatches++;
         }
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
