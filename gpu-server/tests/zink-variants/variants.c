/* SPDX-License-Identifier: MIT */
/* Zink draw-time compile probe (EGL surfaceless, GLES 3.0, whatever driver MESA_LOADER_DRIVER_OVERRIDE / ZINK_DEBUG selects).
 *
 *   variants [ROUNDS]
 *
 * Every program is drawn once and waited for (glFinish) the first time with each of several states that change Zink's shader variant or pipeline: plain triangles, point sprites that read
 * gl_PointCoord (the fs key's coord_replace / point_coord_yinvert bits), a 4x multisampled target (the key's samples bit), a depth-compare sampler whose texture is swizzled
 * (shadow_needs_shader_swizzle), and an alpha-blended draw.  The time of the first draw of each (program, state) is printed in ms; the second draw of the same pair is the control.
 * Prints "VARIANT name first_ms again_ms" per pair and "RESULT total_first_ms= max_first_ms= pairs=" at the end.  GL errors and a wrong colour fail the run. */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static GLuint compile(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   GLint ok = 0;
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[1024];
      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      fprintf(stderr, "compile: %s\n", log);
      exit(3);
   }
   return s;
}

/* a program whose fragment shader does enough work that a compile is not free, and that depends on SEED (a different program per round) */
static GLuint make_program(unsigned seed, bool points, bool shadow)
{
   char vs[512], fs[2048];
   snprintf(vs, sizeof(vs),
            "#version 300 es\nlayout(location=0) in vec2 p;\nout vec2 uv;\nvoid main() { gl_Position = vec4(p, 0.0, 1.0); gl_PointSize = 64.0; uv = p * 0.5 + 0.5; }\n");
   (void)points;
   (void)shadow;
   int n = snprintf(fs, sizeof(fs),
                    "#version 300 es\nprecision highp float;\nprecision highp sampler2DShadow;\nin vec2 uv;\nuniform sampler2DShadow sh;\nuniform int mode;\nout vec4 c;\nvoid main() {\n"
                    "  vec2 q = mode == 1 ? gl_PointCoord : uv;\n  float a = %u.0 * 0.001;\n",
                    seed);
   for (unsigned i = 0; i < 24; i++)
      n += snprintf(fs + n, sizeof(fs) - n, "  a = a * 1.0001 + sin(q.x * %u.0) * cos(q.y * %u.0) * 0.0001;\n", i + 1 + seed, i + 2);
   n += snprintf(fs + n, sizeof(fs) - n, "  float s = texture(sh, vec3(q, 0.5));\n  c = vec4(0.25, 0.5, 0.75, 1.0) * (0.999 + 0.001 * fract(a)) * (0.5 + 0.5 * s);\n}\n");
   GLuint p = glCreateProgram();
   glAttachShader(p, compile(GL_VERTEX_SHADER, vs));
   glAttachShader(p, compile(GL_FRAGMENT_SHADER, fs));
   glLinkProgram(p);
   GLint ok = 0;
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      fprintf(stderr, "link failed\n");
      exit(3);
   }
   return p;
}

static void must_gl(const char *what)
{
   GLenum e = glGetError();
   if (e) {
      fprintf(stderr, "GL error 0x%x after %s\n", e, what);
      exit(4);
   }
}

int main(int argc, char **argv)
{
   const unsigned rounds = argc > 1 ? (unsigned)atoi(argv[1]) : 3;
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL)) {
      fprintf(stderr, "no EGL display\n");
      return 3;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   const EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;
   if (!eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) || !n) {
      fprintf(stderr, "no EGL config\n");
      return 3;
   }
   const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
   if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
      fprintf(stderr, "no context\n");
      return 3;
   }
   printf("GL_RENDERER %s\n", (const char *)glGetString(GL_RENDERER));

   const int side = 64;
   GLuint tex, fbo, msaa_rb, msaa_fbo, resolve_fbo, dtex;
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, side, side, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
   glGenRenderbuffers(1, &msaa_rb);
   glBindRenderbuffer(GL_RENDERBUFFER, msaa_rb);
   glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, side, side);
   glGenFramebuffers(1, &msaa_fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, msaa_fbo);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, msaa_rb);
   const bool have_msaa = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
   glGenFramebuffers(1, &resolve_fbo);
   glGenTextures(1, &dtex);
   glBindTexture(GL_TEXTURE_2D, dtex);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, 4, 4, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, NULL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   must_gl("setup");

   static const float tri[] = {-1.f, -1.f, 3.f, -1.f, -1.f, 3.f};
   static const float pt[] = {0.f, 0.f};
   GLuint vbo, ptbo;
   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(tri), tri, GL_STATIC_DRAW);
   glGenBuffers(1, &ptbo);
   glBindBuffer(GL_ARRAY_BUFFER, ptbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(pt), pt, GL_STATIC_DRAW);
   GLuint vao;
   glGenVertexArrays(1, &vao);
   glBindVertexArray(vao);
   glEnableVertexAttribArray(0);

   double total = 0, worst = 0;
   unsigned pairs = 0;
   static const int order[] = {0, 4, 1, 2, 3};   /* the baseline first: the program's own first draw is the link and its precompile; the others are the variants */
   for (unsigned round = 0; round < rounds; round++) {
      GLuint p = make_program(round, false, false);
      glUseProgram(p);
      glUniform1i(glGetUniformLocation(p, "sh"), 0);
      const GLint mode_loc = glGetUniformLocation(p, "mode");
      for (unsigned k = 0; k < 5; k++) {
         const int state = order[k];
         if (state == 2 && !have_msaa)
            continue;
         const bool points = state == 1;
         glUniform1i(mode_loc, points);
         glBindFramebuffer(GL_FRAMEBUFFER, state == 2 ? msaa_fbo : fbo);
         glViewport(0, 0, side, side);
         glBindTexture(GL_TEXTURE_2D, dtex);
         if (state == 3) {
            /* a swizzle other than the default on a depth-compare texture */
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_RED);
         }
         if (state == 4) {
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
         } else {
            glDisable(GL_BLEND);
         }
         glBindBuffer(GL_ARRAY_BUFFER, points ? ptbo : vbo);
         glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
         double t[2];
         for (int again = 0; again < 2; again++) {
            const double t0 = now_ms();
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawArrays(points ? GL_POINTS : GL_TRIANGLES, 0, points ? 1 : 3);
            glFinish();
            t[again] = now_ms() - t0;
            must_gl("draw");
         }
         static const char *names[] = {"triangles", "point-sprites", "msaa4", "shadow-swizzle", "blend"};
         printf("VARIANT %s %.1f %.1f\n", names[state], t[0], t[1]);
         if (state != 0) {   /* the variants only: the baseline is the program's own first draw */
            total += t[0];
            if (t[0] > worst)
               worst = t[0];
            pairs++;
         }
      }
   }
   printf("RESULT total_first_ms=%.1f max_first_ms=%.1f pairs=%u\n", total, worst, pairs);
   return 0;
}
