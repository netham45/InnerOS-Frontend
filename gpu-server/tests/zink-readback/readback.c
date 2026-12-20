/* SPDX-License-Identifier: MIT */
/* A desktop-GL client for tests/zink-readback (EGL surfaceless, Mesa's Zink over lavapipe): a texel read back after the GPU wrote it, over and over, the way gpud's vrend reads a
 * texture back for a guest (Half-Life 2's load: 1,400 a 15 s window), and a thread that keeps the queue busy beside it.
 *
 *   readback MODE COUNT LOG
 *
 *   MODE read   COUNT frames of: clear a 64x64 texture to a colour (a GPU write that is not flushed: no glFlush, no glFinish), read one texel of it (glReadPixels 1x1, which waits for the
 *               write and the copy) and compare it with the colour
 *   MODE busy   the same, with a second thread on a context of its own (its own batches, the queue shared) that clears a 256x256 target 300 times a frame and glFinish-es (one frame in flight), until the reader is done
 * LOG gets "<begin ns> <end ns>" of every read-back (CLOCK_MONOTONIC: the layer logs its submissions on the same clock).  Prints
 * "RESULT mode= reads= mismatches= mean_ms= p50_ms= p99_ms= busy_frames=".  Exit status 1 on a wrong texel. */
#define _GNU_SOURCE
#define GL_GLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static EGLDisplay dpy;
static EGLConfig cfg;

static uint64_t now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static EGLContext make_context(void)
{
   const EGLint attr[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 3, EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, attr);
   if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
      fprintf(stderr, "no context (egl error 0x%x)\n", eglGetError());
      exit(3);
   }
   return ctx;
}

static GLuint target(int side)
{
   GLuint tex, fbo;
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, side, side, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      fprintf(stderr, "incomplete framebuffer\n");
      exit(3);
   }
   glViewport(0, 0, side, side);
   return fbo;
}

static void colour_of(unsigned frame, uint8_t out[4])
{
   unsigned x = (frame + 1) * 40503u + 0x9e3779b1u;
   x ^= x >> 15;
   x *= 2246822519u;
   x ^= x >> 13;
   out[0] = (uint8_t)x;
   out[1] = (uint8_t)(x >> 8);
   out[2] = (uint8_t)(x >> 16);
   out[3] = 255;
}

static atomic_bool stop;
static atomic_uint busy_frames;

static void *busy_thread(void *arg)
{
   (void)arg;
   eglBindAPI(EGL_OPENGL_API);   /* the bound API is per thread */
   EGLContext ctx = make_context();
   target(256);
   unsigned frame = 0;
   while (!atomic_load(&stop)) {
      uint8_t c[4];
      colour_of(frame++, c);
      for (int i = 0; i < 300; i++) {
         glClearColor(c[0] / 255.f, c[1] / 255.f, (float)(i & 255) / 255.f, 1.f);
         glClear(GL_COLOR_BUFFER_BIT);
      }
      glFinish();   /* one frame in flight: the layer's latency would otherwise let this thread queue thousands of frames */
      atomic_fetch_add(&busy_frames, 1);
   }
   glFinish();
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroyContext(dpy, ctx);
   return NULL;
}

static int cmp_double(const void *a, const void *b)
{
   const double x = *(const double *)a, y = *(const double *)b;
   return x < y ? -1 : x > y;
}

int main(int argc, char **argv)
{
   if (argc < 4) {
      fprintf(stderr, "usage: readback read|busy COUNT LOG\n");
      return 2;
   }
   const bool busy = !strcmp(argv[1], "busy");
   const unsigned count = (unsigned)atoi(argv[2]);
   FILE *flog = fopen(argv[3], "w");
   dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL)) {
      fprintf(stderr, "no EGL display\n");
      return 3;
   }
   eglBindAPI(EGL_OPENGL_API);
   const EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE};
   EGLint n = 0;
   if (!eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) || !n) {
      fprintf(stderr, "no EGL config\n");
      return 3;
   }
   make_context();
   const char *renderer = (const char *)glGetString(GL_RENDERER);
   fprintf(stderr, "renderer: %s\n", renderer ? renderer : "?");
   target(64);
   pthread_t thread;
   if (busy && pthread_create(&thread, NULL, busy_thread, NULL)) {
      fprintf(stderr, "no thread\n");
      return 3;
   }
   double *lat = calloc(count, sizeof(double));
   unsigned mismatches = 0;
   for (unsigned i = 0; i < count; i++) {
      uint8_t want[4], px[4];
      colour_of(i, want);
      glClearColor(want[0] / 255.f, want[1] / 255.f, want[2] / 255.f, 1.f);
      glClear(GL_COLOR_BUFFER_BIT);
      const int x = (int)((i * 7u) % 64u), y = (int)((i * 13u) % 64u);
      const uint64_t t0 = now_ns();
      glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      const uint64_t t1 = now_ns();
      if (px[0] != want[0] || px[1] != want[1] || px[2] != want[2])
         mismatches++;
      lat[i] = (double)(t1 - t0) / 1e6;
      fprintf(flog, "%llu %llu\n", (unsigned long long)t0, (unsigned long long)t1);
   }
   fclose(flog);
   atomic_store(&stop, true);
   if (busy)
      pthread_join(thread, NULL);
   double sum = 0;
   for (unsigned i = 0; i < count; i++)
      sum += lat[i];
   qsort(lat, count, sizeof(double), cmp_double);
   printf("RESULT mode=%s reads=%u mismatches=%u mean_ms=%.2f p50_ms=%.2f p99_ms=%.2f busy_frames=%u glerror=0x%x\n", argv[1], count, mismatches, sum / count, lat[count / 2],
          lat[count * 99 / 100], atomic_load(&busy_frames), glGetError());
   return mismatches ? 1 : 0;
}
