/* SPDX-License-Identifier: MIT */
/* A GLES2 client for gpud's renderer (vrend on Zink) that draws like a Source-engine (ToGL) frame and, optionally, issues occlusion queries the way a game does.  Used by tests/vrend-query
 * (the queries) and as a per-draw cost benchmark (gpud's `draw-sections` and `gl-submit` lines, a CPU profile of gpud-host).
 *
 *   client NAME SECONDS [FLUSH [READ [MODE [QUERY_EVERY]]]]
 *   FLUSH        draws per glFlush (default 233, the heavy Half-Life 2 load windows' draws per submit)
 *   READ         a glReadPixels (a synchronous read-back) every READ flushes (default 3)
 *   MODE 0       HL2-like: a program switch every ~4.5 draws among 24 programs of 1-4 samplers, all the program's samplers rebound every draw, a 24-vec4 constant array and a matrix,
 *                blend toggled, a vertex buffer switched every 4th draw;  1: nothing changes between draws (only glDrawElements);  2: only the texture changes
 *   QUERY_EVERY  an EXT_occlusion_query_boolean query around every Nth draw (HL2: about one per 73); the guest encodes GET_QUERY_RESULT right after END_QUERY, inside the stream; the
 *                client asks for the results of a batch after the NEXT flush, as a game does (those buffers are flushed: the guest does not flush again)
 * With QUERY_EVERY it ends with a proof: eight queries in one batch around a draw that covers the target (result 1) or the same draw with an empty scissor (result 0), polled until
 * available; the exit status is non-zero when one is wrong or never becomes available.
 * Prints "RESULT name= draws= queries= flushes= reads= seconds= draws_per_s= us_per_draw= proof_bad= proof_timeouts= glerror=" on exit. */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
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

#define NPROG 24
#define NTEX 16
#define NVBO 3
#define NCONST 24

struct prog { GLuint id; GLint m, c, t[4]; int nsamp; };

static struct prog make_program(int k)
{
   static const char *vs = "attribute vec2 p; attribute vec2 uv; uniform mat4 m; varying vec2 v; void main() { v = uv; gl_Position = m * vec4(p, 0.0, 1.0); }";
   char fs[1024];
   struct prog p;
   p.nsamp = 1 + (k % 4);
   int n = snprintf(fs, sizeof(fs), "precision mediump float; uniform sampler2D t0, t1, t2, t3; uniform vec4 c[%d]; varying vec2 v; void main() { vec4 r = vec4(%d.0 / 64.0);", NCONST, k);
   for (int i = 0; i < p.nsamp; i++)
      n += snprintf(fs + n, sizeof(fs) - n, " r += texture2D(t%d, v) * c[%d];", i, (k + i) % NCONST);
   snprintf(fs + n, sizeof(fs) - n, " gl_FragColor = r; }");
   p.id = glCreateProgram();
   glAttachShader(p.id, compile(GL_VERTEX_SHADER, vs));
   glAttachShader(p.id, compile(GL_FRAGMENT_SHADER, fs));
   glBindAttribLocation(p.id, 0, "p");
   glBindAttribLocation(p.id, 1, "uv");
   glLinkProgram(p.id);
   p.m = glGetUniformLocation(p.id, "m");
   p.c = glGetUniformLocation(p.id, "c");
   for (int i = 0; i < 4; i++) {
      char nm[8];
      snprintf(nm, sizeof(nm), "t%d", i);
      p.t[i] = glGetUniformLocation(p.id, nm);
   }
   return p;
}

static void use_program(const struct prog *p)
{
   glUseProgram(p->id);
   for (int i = 0; i < p->nsamp; i++)
      glUniform1i(p->t[i], i);
}

int main(int argc, char **argv)
{
   if (argc < 3) {
      fprintf(stderr, "usage: client NAME SECONDS [FLUSH [READ [MODE [QUERY_EVERY]]]]\n");
      return 2;
   }
   const char *name = argv[1];
   const double seconds = atof(argv[2]);
   const unsigned flush_every = argc > 3 ? (unsigned)atoi(argv[3]) : 233;
   const unsigned read_every = argc > 4 ? (unsigned)atoi(argv[4]) : 3;
   const int mode = argc > 5 ? atoi(argv[5]) : 0;
   const unsigned query_every = argc > 6 ? (unsigned)atoi(argv[6]) : 0;        /* an occlusion query around every Nth draw, its availability polled at once (HL2: about one per 73 draws) */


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
   PFNGLGENQUERIESEXTPROC gen_queries = (PFNGLGENQUERIESEXTPROC)eglGetProcAddress("glGenQueriesEXT");
   PFNGLBEGINQUERYEXTPROC begin_query = (PFNGLBEGINQUERYEXTPROC)eglGetProcAddress("glBeginQueryEXT");
   PFNGLENDQUERYEXTPROC end_query = (PFNGLENDQUERYEXTPROC)eglGetProcAddress("glEndQueryEXT");
   PFNGLGETQUERYOBJECTUIVEXTPROC get_query = (PFNGLGETQUERYOBJECTUIVEXTPROC)eglGetProcAddress("glGetQueryObjectuivEXT");
   GLuint qpool[64];
   unsigned long long queries = 0;
   if (query_every && !(gen_queries && begin_query && end_query && get_query)) {
      fprintf(stderr, "%s: no EXT_occlusion_query_boolean\n", name);
      return 3;
   }
   if (query_every)
      gen_queries(64, qpool);

   const int side = 256;
   GLuint fbtex, fbo;
   glGenTextures(1, &fbtex);
   glBindTexture(GL_TEXTURE_2D, fbtex);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, side, side, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fbtex, 0);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      fprintf(stderr, "%s: incomplete framebuffer\n", name);
      return 3;
   }
   glViewport(0, 0, side, side);

   GLuint tex[NTEX];
   glGenTextures(NTEX, tex);
   static uint8_t texels[32 * 32 * 4];
   for (int i = 0; i < NTEX; i++) {
      for (unsigned j = 0; j < sizeof(texels); j++)
         texels[j] = (uint8_t)(j * (i + 3) + i * 17);
      glBindTexture(GL_TEXTURE_2D, tex[i]);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   }

   struct prog prog[NPROG];
   for (int i = 0; i < NPROG; i++)
      prog[i] = make_program(i);

   /* 3 vertex buffers of 1024 interleaved (x, y, u, v) vertices that lie within a 2.5-pixel square (the triangles are a pixel or two), one index buffer of 16-bit indices */
   GLuint vbo[NVBO], ibo;
   static float verts[1024 * 4];
   glGenBuffers(NVBO, vbo);
   for (int b = 0; b < NVBO; b++) {
      for (int i = 0; i < 1024; i++) {
         float t = (float)((i * 37 + b * 101) % 1024) / 1024.f;
         verts[i * 4 + 0] = -0.5f + 0.02f * (float)(i % 32) / 32.f + 0.001f * (float)b;
         verts[i * 4 + 1] = -0.5f + 0.02f * (float)(i / 32) / 32.f;
         verts[i * 4 + 2] = t;
         verts[i * 4 + 3] = (float)(i % 32) / 32.f;
      }
      glBindBuffer(GL_ARRAY_BUFFER, vbo[b]);
      glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
   }
   static uint16_t idx[4096];
   for (int i = 0; i < 4096; i++)
      idx[i] = (uint16_t)((i * 7) % 1024);
   glGenBuffers(1, &ibo);
   glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
   glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
   glEnableVertexAttribArray(0);
   glEnableVertexAttribArray(1);
   glBindBuffer(GL_ARRAY_BUFFER, vbo[0]);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (void *)0);
   glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (void *)8);

   static const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
   float m[16];
   float c[NCONST * 4];
   memcpy(m, ident, sizeof(m));
   for (int i = 0; i < NCONST * 4; i++)
      c[i] = 0.25f + (float)(i % 5) / 16.f;
   int cur_prog = 0, cur_vbo = 0;
   use_program(&prog[0]);
   glActiveTexture(GL_TEXTURE0);
   glBindTexture(GL_TEXTURE_2D, tex[0]);
   glDisable(GL_BLEND);
   glClearColor(0.f, 0.f, 0.f, 1.f);
   glClear(GL_COLOR_BUFFER_BIT);
   glFlush();

   unsigned long long draws = 0, flushes = 0;
   const uint64_t t0 = now_ns();
   uint8_t px[4];
   unsigned long long prev_end = 0, batch_end = 0, reads = 0;
   while ((now_ns() - t0) / 1e9 < seconds) {
      for (unsigned k = 0; k < flush_every; k++) {
         const unsigned long long i = draws++;
         if (mode == 0) {
            if (i % 9 == 0) {                              /* a program switch every 4.5 draws (two stages each in the stream) */
               cur_prog = (cur_prog + 1) % NPROG;
               use_program(&prog[cur_prog]);
            } else if (i % 9 == 5) {
               cur_prog = (cur_prog + 7) % NPROG;
               use_program(&prog[cur_prog]);
            }
            for (int s = 0; s < prog[cur_prog].nsamp; s++) {
               glActiveTexture(GL_TEXTURE0 + s);
               glBindTexture(GL_TEXTURE_2D, tex[(i * 5 + (unsigned)s * 3) % NTEX]);
            }
            m[12] = (float)((i * 13) % 64) / 256.f;
            c[0] = 0.5f + (float)(i % 7) / 16.f;
            glUniformMatrix4fv(prog[cur_prog].m, 1, GL_FALSE, m);
            glUniform4fv(prog[cur_prog].c, NCONST, c);
            if (i % 2)
               glEnable(GL_BLEND);
            else
               glDisable(GL_BLEND);
            if (i % 4 == 0) {
               cur_vbo = (cur_vbo + 1) % NVBO;
               glBindBuffer(GL_ARRAY_BUFFER, vbo[cur_vbo]);
               glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (void *)0);
               glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (void *)8);
            }
         } else if (mode == 2) {
            glBindTexture(GL_TEXTURE_2D, tex[(i * 5) % NTEX]);
         }
         GLuint q = 0;
         if (query_every && i % query_every == 0) {
            q = qpool[queries % 64];
            begin_query(GL_ANY_SAMPLES_PASSED_EXT, q);
         }
         glDrawElements(GL_TRIANGLES, 60 + (unsigned)(i % 5) * 6, GL_UNSIGNED_SHORT, (void *)(uintptr_t)(((i * 12) % 2048) * 2));
         if (q) {
            end_query(GL_ANY_SAMPLES_PASSED_EXT);
            queries++;
         }
      }
      glFlush();
      if (query_every) {               /* the result of every query of the PREVIOUS batch is asked for: those buffers were flushed, so the guest does not flush again */
         for (unsigned long long j = prev_end; j < batch_end; j++) {
            GLuint avail = 0;
            get_query(qpool[j % 64], GL_QUERY_RESULT_AVAILABLE_EXT, &avail);
         }
         prev_end = batch_end;
         batch_end = queries;
      }
      if (++flushes % read_every == 0) {
         glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
         reads++;
      }
   }
   glFinish();
   glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   reads++;
   const double secs = (double)(now_ns() - t0) / 1e9;

   /* The proof that a query polled inside the stream still gets its right answer: eight queries in ONE batch, each around a draw of a triangle that covers the target (the even ones: result 1) or
    * of the same triangle with an empty scissor (the odd ones: 0); the batch is flushed, every query is polled until it is available (3 s at most) and its result compared. */
   unsigned proof_bad = 0, proof_timeouts = 0;
   if (query_every) {
      static const float big[12] = {-1.f, -1.f, 0.f, 0.f, 3.f, -1.f, 1.f, 0.f, -1.f, 3.f, 0.f, 1.f};
      GLuint bvbo;
      glGenBuffers(1, &bvbo);
      glBindBuffer(GL_ARRAY_BUFFER, bvbo);
      glBufferData(GL_ARRAY_BUFFER, sizeof(big), big, GL_STATIC_DRAW);
      glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (void *)0);
      glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (void *)8);
      use_program(&prog[0]);
      glBindTexture(GL_TEXTURE_2D, tex[0]);
      glUniformMatrix4fv(prog[0].m, 1, GL_FALSE, ident);
      glUniform4fv(prog[0].c, NCONST, c);
      glDisable(GL_BLEND);
      for (int k = 0; k < 8; k++) {
         begin_query(GL_ANY_SAMPLES_PASSED_EXT, qpool[k]);
         if (k & 1) {
            glEnable(GL_SCISSOR_TEST);
            glScissor(0, 0, 0, 0);
         } else {
            glDisable(GL_SCISSOR_TEST);
         }
         glDrawArrays(GL_TRIANGLES, 0, 3);
         end_query(GL_ANY_SAMPLES_PASSED_EXT);
      }
      glDisable(GL_SCISSOR_TEST);
      glFlush();
      for (int k = 0; k < 8; k++) {
         GLuint avail = 0, res = 7;
         const uint64_t until = now_ns() + 3000000000ull;
         while (!avail && now_ns() < until)
            get_query(qpool[k], GL_QUERY_RESULT_AVAILABLE_EXT, &avail);
         if (!avail) {
            proof_timeouts++;
            continue;
         }
         get_query(qpool[k], GL_QUERY_RESULT_EXT, &res);
         if (res != (GLuint)!(k & 1))
            proof_bad++;
      }
   }
   printf("RESULT name=%s draws=%llu queries=%llu flushes=%llu reads=%llu seconds=%.2f draws_per_s=%.0f us_per_draw=%.2f proof_bad=%u proof_timeouts=%u glerror=0x%x\n", name, draws, queries, flushes, reads, secs,
          (double)draws / secs, secs * 1e6 / (double)draws, proof_bad, proof_timeouts, glGetError());
   return proof_bad || proof_timeouts;
}
