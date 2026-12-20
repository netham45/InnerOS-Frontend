/* A GLES2 client that owns two GL contexts of one connection and hands the thread between them, the way togl hands Half-Life 2's one context between threads and the way every
 * second context of a Mesa virgl client is a vrend sub context (CREATE_SUB_CTX, SET_SUB_CTX on each eglMakeCurrent, DESTROY_SUB_CTX).  Each context renders into a framebuffer object
 * of its own in a colour of its own and reads one pixel back; a switch that did not take (the host dropped SET_SUB_CTX, or never created the sub context) draws the wrong colour or
 * nothing.
 *
 *   client NAME ROUNDS
 * Prints "RESULT name= rounds= bad= glerror=" and exits 0 when every read-back was right. */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>

struct side {
   EGLContext ctx;
   GLuint tex, fbo;
   unsigned char rgb[3];
};

static int setup(struct side *s)
{
   glGenTextures(1, &s->tex);
   glBindTexture(GL_TEXTURE_2D, s->tex);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glGenFramebuffers(1, &s->fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->tex, 0);
   return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

/* clear this context's framebuffer in its colour and read a pixel back: 0 when it is that colour */
static int draw_and_check(const struct side *s)
{
   unsigned char px[4] = {0};

   glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
   glViewport(0, 0, 16, 16);
   glClearColor(s->rgb[0] / 255.f, s->rgb[1] / 255.f, s->rgb[2] / 255.f, 1.f);
   glClear(GL_COLOR_BUFFER_BIT);
   glReadPixels(3, 5, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   return px[0] != s->rgb[0] || px[1] != s->rgb[1] || px[2] != s->rgb[2];
}

int main(int argc, char **argv)
{
   if (argc < 3) {
      fprintf(stderr, "usage: client NAME ROUNDS\n");
      return 2;
   }
   const char *name = argv[1];
   const int rounds = atoi(argv[2]);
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
   struct side a = {.rgb = {200, 20, 10}}, b = {.rgb = {10, 180, 40}};

   a.ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
   b.ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
   if (a.ctx == EGL_NO_CONTEXT || b.ctx == EGL_NO_CONTEXT) {
      fprintf(stderr, "%s: eglCreateContext failed (0x%x)\n", name, eglGetError());
      return 3;
   }
   if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, a.ctx) || !setup(&a)) {
      fprintf(stderr, "%s: context A is not usable (0x%x)\n", name, eglGetError());
      return 3;
   }
   if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, b.ctx) || !setup(&b)) {
      fprintf(stderr, "%s: context B is not usable (0x%x)\n", name, eglGetError());
      return 3;
   }
   int bad = 0;
   GLenum err = GL_NO_ERROR;

   for (int i = 0; i < rounds; i++) {
      struct side *s = i & 1 ? &b : &a;

      if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, s->ctx)) {
         bad++;
         continue;
      }
      bad += draw_and_check(s);
      if (!err)
         err = glGetError();
   }
   /* the second context goes away while the first is current (DESTROY_SUB_CTX), and the first still draws */
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, a.ctx);
   eglDestroyContext(dpy, b.ctx);
   bad += draw_and_check(&a);
   if (!err)
      err = glGetError();
   printf("RESULT name=%s rounds=%d bad=%d glerror=0x%x\n", name, rounds, bad, err);
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglTerminate(dpy);
   return bad || err ? 1 : 0;
}
