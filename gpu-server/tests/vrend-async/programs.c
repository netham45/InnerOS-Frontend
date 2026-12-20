/* SPDX-License-Identifier: MIT */
/* A GLES2 client for tests/vrend-async/binary-cache.py (EGL surfaceless, an FBO of RGBA8): links N programs that differ in the text of their fragment shader, draws with each and
 * checks the pixels.
 *
 *   programs NAME N [reverse]
 *
 * Prints "RESULT name= programs= mismatches=" on exit; exit status 1 when a pixel was wrong. */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

int main(int argc, char **argv)
{
   if (argc < 3) {
      fprintf(stderr, "usage: programs NAME N [reverse]\n");
      return 2;
   }
   const char *name = argv[1];
   const int count = atoi(argv[2]);
   const int reverse = argc > 3 && !strcmp(argv[3], "reverse");   /* the programs in the opposite order: the ones a run made last are the first to be asked for */

   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL))
      return 3;
   eglBindAPI(EGL_OPENGL_ES_API);
   const EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;
   if (!eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) || !n)
      return 3;
   const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
   if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
      return 3;

   const int side = 16;
   GLuint tex, fbo;
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, side, side, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
      return 3;
   glViewport(0, 0, side, side);
   static const float tri[] = {-1.f, -1.f, 3.f, -1.f, -1.f, 3.f};
   GLuint vbo;
   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(tri), tri, GL_STATIC_DRAW);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);

   unsigned mismatches = 0;
   for (int i = 0; i < count; i++) {
      const int k = reverse ? count - 1 - i : i;
      /* the constant of the discard test differs from program to program: so does the text the host's GLSL generator makes of it, and so does the key of the program */
      char fs[256];
      snprintf(fs, sizeof(fs), "precision highp float; uniform vec4 c; void main() { if (c.a > %d.5) discard; gl_FragColor = vec4(c.bgr, 1.0); }", k + 1);
      GLuint prog = glCreateProgram();
      glAttachShader(prog, compile(GL_VERTEX_SHADER, "attribute vec2 p; void main() { gl_Position = vec4(p, 0.0, 1.0); }"));
      glAttachShader(prog, compile(GL_FRAGMENT_SHADER, fs));
      glBindAttribLocation(prog, 0, "p");
      glLinkProgram(prog);
      glUseProgram(prog);
      const uint8_t c[3] = {(uint8_t)(k * 7 + 1), (uint8_t)(k * 13 + 5), (uint8_t)(k * 29 + 9)};
      glUniform4f(glGetUniformLocation(prog, "c"), c[0] / 255.f, c[1] / 255.f, c[2] / 255.f, 1.f);
      glClearColor(0.f, 0.f, 0.f, 1.f);
      glClear(GL_COLOR_BUFFER_BIT);
      glDrawArrays(GL_TRIANGLES, 0, 3);
      uint8_t px[4];
      glReadPixels(side / 2, side / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      if (px[0] != c[2] || px[1] != c[1] || px[2] != c[0])
         mismatches++;
   }
   printf("RESULT name=%s programs=%d mismatches=%u glerror=0x%x\n", name, count, mismatches, glGetError());
   return mismatches ? 1 : 0;
}
