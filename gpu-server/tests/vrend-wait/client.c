/* SPDX-License-Identifier: MIT */
/* A GLES2 client for tests/vrend-wait (EGL surfaceless, an FBO of RGBA8): draws and checks what it drew, frame after frame, and logs when each frame ended.
 *
 *   client NAME SECONDS FRAMES_LOG [BIG_AT_MS [BIG_SIDE [KIND]]]
 *
 * One frame: clear the FBO to a colour that depends on the client and the frame, draw a triangle covering the whole target in another colour, read four pixels back
 * and compare them with what the frame must have produced.  A mismatch is rendering that went wrong.  With BIG_AT_MS the client also, once, allocates a BIG_SIDE x BIG_SIDE
 * texture (default 4096: 64 MiB), uploads to it, renders to it and reads it back, the way the allocation the test pauses (layer.c) is made from inside a GL call; its
 * pixels are checked as well.  Prints "RESULT name= frames= mismatches= max_gap_ms= big_ms= big_ok=" on exit; FRAMES_LOG gets one CLOCK_MONOTONIC ns per finished frame. */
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


struct gl_state {
   GLint loc;
   GLuint fbo, vbo;
   int side;
   const float *tri;
};

/* One big operation of the given kind (an allocation made from inside GL calls); 1 when what it drew reads back right. */
static unsigned big_op(const struct gl_state *g, const char *kind, int big_side)
{
   const GLint loc = g->loc;
   const GLuint fbo = g->fbo, vbo = g->vbo;
   const int side = g->side;
   const float *tri = g->tri;
         unsigned big_ok = 1;
         if (!strcmp(kind, "blend")) {      /* a state call vrend executes while it decodes this stream: tests/vrend-wait/state_delay.c stalls it */
            glBlendColor(0.4375f, 0.5f, 0.8125f, 1.0f);
            glEnable(GL_BLEND);                              /* the guest's driver sends the colour only for a blend that reads it */
            glBlendFunc(GL_CONSTANT_COLOR, GL_ZERO);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glDisable(GL_BLEND);
            glBlendColor(0.f, 0.f, 0.f, 0.f);
            return 1;
         }
         if (!strcmp(kind, "rbo")) {
            GLuint rb, bfbo;
            glGenRenderbuffers(1, &rb);
            glBindRenderbuffer(GL_RENDERBUFFER, rb);
            glRenderbufferStorage(GL_RENDERBUFFER, GL_RGB565, big_side, big_side);
            glGenFramebuffers(1, &bfbo);
            glBindFramebuffer(GL_FRAMEBUFFER, bfbo);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
            glViewport(0, 0, big_side, big_side);
            glUniform4f(loc, 1.f, 0.f, 0.f, 1.f);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            uint8_t px[4];
            glReadPixels(big_side - 5, big_side - 7, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            big_ok = px[0] == 255 && px[1] == 0 && px[2] == 0;
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            glViewport(0, 0, side, side);
            glDeleteFramebuffers(1, &bfbo);
            glDeleteRenderbuffers(1, &rb);
         } else if (!strcmp(kind, "vbo")) {
            const size_t bytes = (size_t)big_side * big_side * 2;
            float *v = malloc(bytes);
            for (size_t i = 0; i < bytes / sizeof(float); i++)
               v[i] = i < 6 ? tri[i] : 0.f;
            GLuint big;
            glGenBuffers(1, &big);
            glBindBuffer(GL_ARRAY_BUFFER, big);
            glBufferData(GL_ARRAY_BUFFER, bytes, v, GL_STATIC_DRAW);
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
            glUniform4f(loc, 0.f, 1.f, 0.f, 1.f);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            uint8_t px[4];
            glReadPixels(5, 5, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            big_ok = px[0] == 0 && px[1] == 255 && px[2] == 0;
            glBindBuffer(GL_ARRAY_BUFFER, vbo);
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
            glDeleteBuffers(1, &big);
            free(v);
         } else {
         GLuint big, bfbo;
         glGenTextures(1, &big);
         glBindTexture(GL_TEXTURE_2D, big);
         const size_t bytes = (size_t)big_side * big_side * 4;
         uint8_t *data = malloc(bytes);
         for (size_t i = 0; i < bytes; i += 4) {
            data[i] = (uint8_t)(i >> 12);
            data[i + 1] = (uint8_t)(i >> 20);
            data[i + 2] = 7;
            data[i + 3] = 255;
         }
         glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, big_side, big_side, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
         glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, strcmp(kind, "mip") ? GL_NEAREST : GL_NEAREST_MIPMAP_NEAREST);
         if (!strcmp(kind, "mip"))
            glGenerateMipmap(GL_TEXTURE_2D);
         glGenFramebuffers(1, &bfbo);
         glBindFramebuffer(GL_FRAMEBUFFER, bfbo);
         glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, big, 0);
         /* what was uploaded reads back, then a draw over the whole texture changes every pixel */
         uint8_t px[4];
         const size_t probe = ((size_t)(big_side / 2) * big_side + big_side / 3) * 4;
         glReadPixels(big_side / 3, big_side / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
         big_ok = px[0] == data[probe] && px[1] == data[probe + 1] && px[2] == data[probe + 2] ? 1 : 0;
         glViewport(0, 0, big_side, big_side);
         uint8_t c[4] = {11, 222, 33, 255};
         glUniform4f(loc, c[0] / 255.f, c[1] / 255.f, c[2] / 255.f, 1.f);
         glDrawArrays(GL_TRIANGLES, 0, 3);
         glReadPixels(big_side - 5, big_side - 7, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
         if (px[0] != c[0] || px[1] != c[1] || px[2] != c[2])
            big_ok = 0;
         free(data);
         glBindFramebuffer(GL_FRAMEBUFFER, fbo);
         glViewport(0, 0, side, side);
         glDeleteFramebuffers(1, &bfbo);
         glDeleteTextures(1, &big);
         }
         return big_ok;
}

int main(int argc, char **argv)
{
   if (argc < 4) {
      fprintf(stderr, "usage: client NAME SECONDS FRAMES_LOG [BIG_AT_MS [BIG_SIDE [KIND]]]\n");
      return 2;
   }
   const char *name = argv[1];
   const double seconds = atof(argv[2]);
   const uint64_t big_at_ms = argc > 4 ? strtoull(argv[4], NULL, 0) : 0;
   const int big_side = argc > 5 ? atoi(argv[5]) : 4096;
   const char *kind = argc > 6 ? argv[6] : "tex";   /* tex: a texture, uploaded, drawn on; rbo: a renderbuffer; vbo: a vertex buffer; mip: a texture and its mip chain; churn: tex over and over */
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
   GLuint prog = glCreateProgram();
   glAttachShader(prog, compile(GL_VERTEX_SHADER, "attribute vec2 p; void main() { gl_Position = vec4(p, 0.0, 1.0); }"));
   glAttachShader(prog, compile(GL_FRAGMENT_SHADER, "precision highp float; uniform vec4 c; void main() { gl_FragColor = c; }"));
   glBindAttribLocation(prog, 0, "p");
   glLinkProgram(prog);
   glUseProgram(prog);
   const GLint loc = glGetUniformLocation(prog, "c");
   static const float tri[] = {-1.f, -1.f, 3.f, -1.f, -1.f, 3.f};   /* covers the whole target */
   GLuint vbo;
   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(tri), tri, GL_STATIC_DRAW);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);

   unsigned frames = 0, mismatches = 0, big_ok = 2;   /* big_ok: 2 = no big operation */
   double max_gap_ms = 0, big_ms = 0;
   const uint64_t t0 = now_ns();
   uint64_t last = t0;
   bool big_done = !big_at_ms;
   const bool churn = !strcmp(kind, "churn");   /* churn: the big operation, over and over, every 100 ms after BIG_AT_MS (BIG_SIDE 512: 1 MiB) */
   uint64_t next_churn = 0;
   while ((now_ns() - t0) / 1e9 < seconds) {
      if (churn && big_done && now_ns() >= next_churn) {
         const uint64_t c0 = now_ns();
         const struct gl_state gs = {loc, fbo, vbo, side, tri};
         if (!big_op(&gs, "tex", big_side))
            big_ok = 0;
         if ((now_ns() - c0) / 1e6 > big_ms)
            big_ms = (now_ns() - c0) / 1e6;
         next_churn = now_ns() + 100000000ull;
      }
      if (!big_done && (now_ns() - t0) / 1000000 >= big_at_ms) {
         big_done = true;
         const uint64_t b0 = now_ns();
         const struct gl_state gs = {loc, fbo, vbo, side, tri};
         big_ok = big_op(&gs, !strcmp(kind, "churn") ? "tex" : kind, big_side);
         big_ms = (now_ns() - b0) / 1e6;
         if (churn) next_churn = now_ns() + 100000000ull;
      }
      uint8_t clear[4], draw[4], px[4];
      colour_of(id, frames, 0, clear);
      colour_of(id, frames, 1, draw);
      glClearColor(clear[0] / 255.f, clear[1] / 255.f, clear[2] / 255.f, 1.f);
      glClear(GL_COLOR_BUFFER_BIT);
      glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      if (px[0] != clear[0] || px[1] != clear[1] || px[2] != clear[2])
         mismatches++;
      glUniform4f(loc, draw[0] / 255.f, draw[1] / 255.f, draw[2] / 255.f, 1.f);
      glDrawArrays(GL_TRIANGLES, 0, 3);
      static const int at[4][2] = {{side / 2, side / 2}, {2, 2}, {side - 3, side - 3}, {side - 3, 2}};
      for (int i = 0; i < 4; i++) {
         glReadPixels(at[i][0], at[i][1], 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
         if (px[0] != draw[0] || px[1] != draw[1] || px[2] != draw[2])
            mismatches++;
      }
      const uint64_t t = now_ns();
      if (flog) fprintf(flog, "%llu\n", (unsigned long long)t);
      if (frames && (t - last) / 1e6 > max_gap_ms)
         max_gap_ms = (t - last) / 1e6;
      last = t;
      frames++;
   }
   if (flog) fclose(flog);
   printf("RESULT name=%s frames=%u mismatches=%u max_gap_ms=%.1f big_ms=%.1f big_ok=%u glerror=0x%x\n", name, frames, mismatches, max_gap_ms, big_ms, big_ok, glGetError());
   return mismatches || big_ok == 0 ? 1 : 0;
}
