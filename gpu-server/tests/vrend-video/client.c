/* SPDX-License-Identifier: MIT */
/* A GLES3 client that uploads video frames the way a browser's GPU process does and checks every texel it uploaded.
 *
 *   client NAME [FRAMES]
 *
 * A software-decoded frame is three R8 planes (Y, U, V: the chroma planes half the size, rounded up) or an R8 and an RG8 plane (NV12), in the decoder's own row stride; a converted
 * one is an RGBA8, BGRA8, RGB565 or (10-bit sources) R16 texture.  They are uploaded with glTexImage2D / glTexSubImage2D under GL_UNPACK_ROW_LENGTH, GL_UNPACK_ALIGNMENT and
 * GL_UNPACK_SKIP_*, from client memory or from a pixel-unpack buffer (the GPU process's async upload), into a new texture every frame (a video never stops allocating: resources
 * created, attached, used and unreferenced at the frame rate).  What reached the host is checked by sampling the texture in a shader (texelFetch) into an RGBA8 target and reading
 * that back: every texel, against the pattern that was uploaded.  A format the context does not offer is skipped (SKIP).
 *
 * Prints one line per case ("CASE name w x h stride align path frames planes mismatches first=x,y,c got/want") and "RESULT name= cases= mismatches=" on exit; the exit status is 1
 * when any texel differs. */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef GL_R16_EXT
#define GL_R16_EXT 0x822A
#endif

static unsigned total_mismatches, total_cases, total_skipped;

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
      fprintf(stderr, "shader: %s\n", log);
      exit(3);
   }
   return s;
}

/* The logical value of one channel of one texel: depends on the plane, the frame, the position and a seed, so a texel that arrives from another frame, plane or place differs. */
static uint8_t pat(unsigned seed, unsigned plane, unsigned frame, unsigned x, unsigned y, unsigned c)
{
   unsigned v = seed * 2654435761u + plane * 40503u + frame * 0x9e3779b1u + x * 73856093u + y * 19349663u + c * 83492791u;
   v ^= v >> 15;
   v *= 2246822519u;
   v ^= v >> 13;
   return (uint8_t)(v ^ (v >> 8));
}

enum packer { P_PLAIN, P_BGRA, P_565, P_R16 };
struct fmt {
   const char *name;
   GLenum internal, format, type;
   unsigned channels, bpp, tol;   /* logical channels the shader returns, bytes a texel takes in memory, the difference that is still the same value */
   enum packer packer;
   const char *ext;               /* the extension the context must offer, or NULL */
};
static const struct fmt F_R8 = {"R8", GL_R8, GL_RED, GL_UNSIGNED_BYTE, 1, 1, 0, P_PLAIN, NULL};
static const struct fmt F_RG8 = {"RG8", GL_RG8, GL_RG, GL_UNSIGNED_BYTE, 2, 2, 0, P_PLAIN, NULL};
static const struct fmt F_RGBA8 = {"RGBA8", GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, 4, 0, P_PLAIN, NULL};
static const struct fmt F_BGRA8 = {"BGRA8", GL_BGRA_EXT, GL_BGRA_EXT, GL_UNSIGNED_BYTE, 4, 4, 0, P_BGRA, "GL_EXT_texture_format_BGRA8888"};
static const struct fmt F_565 = {"RGB565", GL_RGB565, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, 3, 2, 8, P_565, NULL};
static const struct fmt F_R16 = {"R16", GL_R16_EXT, GL_RED, GL_UNSIGNED_SHORT, 1, 2, 1, P_R16, "GL_EXT_texture_norm16"};

static void pack(const struct fmt *f, const uint8_t *c, uint8_t *mem)
{
   switch (f->packer) {
   case P_PLAIN:
      memcpy(mem, c, f->channels);
      break;
   case P_BGRA:
      mem[0] = c[2], mem[1] = c[1], mem[2] = c[0], mem[3] = c[3];
      break;
   case P_565: {
      const unsigned v = ((c[0] >> 3) << 11) | ((c[1] >> 2) << 5) | (c[2] >> 3);
      mem[0] = (uint8_t)v, mem[1] = (uint8_t)(v >> 8);
      break;
   }
   case P_R16:
      mem[0] = c[0], mem[1] = c[0];   /* 0xCCCC: sampled as c/255 */
      break;
   }
}

static GLuint prog, fbo, target_tex;
static GLint u_size;
static int target_w, target_h;

static bool have_ext(const char *ext)
{
   const char *all = (const char *)glGetString(GL_EXTENSIONS);
   return all && strstr(all, ext);
}

static void setup_target(int w, int h)
{
   if (target_w == w && target_h == h)
      return;
   if (target_tex)
      glDeleteTextures(1, &target_tex);
   glGenTextures(1, &target_tex);
   glBindTexture(GL_TEXTURE_2D, target_tex);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target_tex, 0);
   target_w = w;
   target_h = h;
}

/* Reads `tex` (w x h of `f`) back through a shader into `out` (w*h*channels logical bytes). */
static void read_plane(GLuint tex, int w, int h, const struct fmt *f, uint8_t *out)
{
   uint8_t *rgba = malloc((size_t)w * h * 4);

   setup_target(w, h);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glViewport(0, 0, w, h);
   glUseProgram(prog);
   glActiveTexture(GL_TEXTURE0);
   glBindTexture(GL_TEXTURE_2D, tex);
   glUniform2i(u_size, w, h);
   glDrawArrays(GL_TRIANGLES, 0, 3);
   glPixelStorei(GL_PACK_ALIGNMENT, 1);
   glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
   for (int y = 0; y < h; y++)
      for (int x = 0; x < w; x++)
         for (unsigned c = 0; c < f->channels; c++)
            out[((size_t)y * w + x) * f->channels + c] = rgba[((size_t)y * w + x) * 4 + c];
   free(rgba);
}

struct upload { int w, h, stride_px, align, skip_x, skip_y; bool pbo, sub; };

/* Uploads one plane; the buffer holds rows of `stride_px` texels (plus the skipped lead-in), the padding poisoned; `want` gets the logical channels the texture must hold. */
static GLuint upload_plane(const struct upload *u, const struct fmt *f, unsigned seed, unsigned plane, unsigned frame, uint8_t *want)
{
   const size_t bpp = f->bpp;
   /* the distance between rows: ROW_LENGTH (or the width) texels, rounded up to GL_UNPACK_ALIGNMENT */
   const size_t row = (size_t)(u->stride_px ? u->stride_px : u->w) * bpp;
   const size_t rowbytes = (row + (size_t)u->align - 1) / (size_t)u->align * (size_t)u->align;
   const size_t total = (size_t)(u->skip_y + u->h) * rowbytes + (size_t)u->skip_x * bpp + 64;
   uint8_t *buf = malloc(total);
   memset(buf, 0xEE, total);
   for (int y = 0; y < u->h; y++)
      for (int x = 0; x < u->w; x++) {
         uint8_t c[4];
         for (unsigned i = 0; i < f->channels; i++) {
            c[i] = pat(seed, plane, frame, (unsigned)x, (unsigned)y, i);
            want[((size_t)y * u->w + x) * f->channels + i] = f->packer == P_565 ? (uint8_t)(i == 1 ? (c[i] >> 2) * 255 / 63 : (c[i] >> 3) * 255 / 31) : c[i];
         }
         pack(f, c, &buf[((size_t)(u->skip_y + y)) * rowbytes + ((size_t)(u->skip_x + x)) * bpp]);
      }
   if (getenv("VRENDVIDEO_CONTROL") && plane == 0 && frame == 1)   /* the control: one texel of the expectation is wrong, the case must report it */
      want[(size_t)(u->h / 2) * u->w * f->channels + (size_t)(u->w / 2) * f->channels] ^= 0x55;
   GLuint tex;
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glPixelStorei(GL_UNPACK_ALIGNMENT, u->align);
   glPixelStorei(GL_UNPACK_ROW_LENGTH, u->stride_px);
   glPixelStorei(GL_UNPACK_SKIP_PIXELS, u->skip_x);
   glPixelStorei(GL_UNPACK_SKIP_ROWS, u->skip_y);
   const void *src = buf;
   GLuint pbo = 0;
   if (u->pbo) {
      glGenBuffers(1, &pbo);
      glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
      glBufferData(GL_PIXEL_UNPACK_BUFFER, (GLsizeiptr)total, NULL, GL_STREAM_DRAW);
      void *m = glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, (GLsizeiptr)total, GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT);
      if (m) {
         memcpy(m, buf, total);
         glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
      } else {
         glBufferSubData(GL_PIXEL_UNPACK_BUFFER, 0, (GLsizeiptr)total, buf);
      }
      src = NULL;
   }
   if (u->sub) {
      glTexImage2D(GL_TEXTURE_2D, 0, f->internal, u->w, u->h, 0, f->format, f->type, NULL);
      glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, u->w, u->h, f->format, f->type, src);
   } else {
      glTexImage2D(GL_TEXTURE_2D, 0, f->internal, u->w, u->h, 0, f->format, f->type, src);
   }
   if (u->pbo) {
      glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
      glDeleteBuffers(1, &pbo);
   }
   glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
   glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
   glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
   glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
   free(buf);
   return tex;
}

static unsigned compare(const uint8_t *got, const uint8_t *want, int w, int h, unsigned channels, unsigned tol, char *first, size_t firstlen)
{
   unsigned bad = 0;
   for (int y = 0; y < h; y++)
      for (int x = 0; x < w; x++)
         for (unsigned c = 0; c < channels; c++) {
            const size_t i = ((size_t)y * w + x) * channels + c;
            const int d = (int)got[i] - (int)want[i];
            if (d > (int)tol || d < -(int)tol) {
               if (!bad)
                  snprintf(first, firstlen, "first=%d,%d,c%u got 0x%02x want 0x%02x", x, y, c, got[i], want[i]);
               bad++;
            }
         }
   return bad;
}

enum frame_kind { I420, NV12, SINGLE };

/* One case: `frames` frames, each uploading its planes (a new texture per plane and frame, the old ones deleted after the frame) and checking them. */
static void run_case(const char *name, enum frame_kind kind, const struct fmt *single, int w, int h, int stride_px, int align, int skip_x, int skip_y, bool pbo, bool sub, unsigned frames)
{
   unsigned bad = 0, planes_checked = 0;
   char first[128] = "";
   const int cw = (w + 1) / 2, ch = (h + 1) / 2;
   const int cstride = (stride_px + 1) / 2;
   const struct fmt *f0 = kind == SINGLE ? single : &F_R8;

   if (f0->ext && !have_ext(f0->ext)) {
      total_skipped++;
      printf("SKIP %-22s %s (no %s)\n", name, f0->name, f0->ext);
      return;
   }
   for (unsigned frame = 0; frame < frames; frame++) {
      const unsigned n = kind == I420 ? 3 : kind == NV12 ? 2 : 1;
      struct { struct upload u; const struct fmt *f; } p[3] = {
         {{w, h, stride_px, align, skip_x, skip_y, pbo, sub}, f0},
         {{cw, ch, cstride, align, skip_x, skip_y, pbo, sub}, kind == NV12 ? &F_RG8 : &F_R8},
         {{cw, ch, cstride, align, skip_x, skip_y, pbo, sub}, &F_R8},
      };
      GLuint tex[3];
      uint8_t *want[3], *got[3];

      for (unsigned i = 0; i < n; i++) {
         want[i] = malloc((size_t)p[i].u.w * p[i].u.h * p[i].f->channels);
         got[i] = malloc((size_t)p[i].u.w * p[i].u.h * p[i].f->channels);
         tex[i] = upload_plane(&p[i].u, p[i].f, (unsigned)w * 31u + (unsigned)stride_px, i, frame, want[i]);
      }
      for (unsigned i = 0; i < n; i++) {
         read_plane(tex[i], p[i].u.w, p[i].u.h, p[i].f, got[i]);
         bad += compare(got[i], want[i], p[i].u.w, p[i].u.h, p[i].f->channels, p[i].f->tol, first, sizeof(first));
         planes_checked++;
      }
      for (unsigned i = 0; i < n; i++) {
         glDeleteTextures(1, &tex[i]);
         free(want[i]);
         free(got[i]);
      }
      if (glGetError() != GL_NO_ERROR) {
         bad++;
         snprintf(first, sizeof(first), "GL error");
      }
   }
   total_cases++;
   total_mismatches += bad;
   printf("CASE %-22s %-6s %4dx%-4d stride=%-4d align=%d skip=%d,%d %s%s frames=%u planes=%u mismatches=%u %s\n", name, kind == SINGLE ? f0->name : kind == NV12 ? "nv12" : "i420", w, h,
          stride_px, align, skip_x, skip_y, pbo ? "pbo " : "mem ", sub ? "sub " : "full", frames, planes_checked, bad, first);
   fflush(stdout);
}

int main(int argc, char **argv)
{
   const char *name = argc > 1 ? argv[1] : "V";
   const unsigned frames = argc > 2 ? (unsigned)atoi(argv[2]) : 6;

   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL)) {
      fprintf(stderr, "%s: no EGL display\n", name);
      return 3;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   const EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;
   if (!eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) || !n) {
      fprintf(stderr, "%s: no ES3 EGL config\n", name);
      return 3;
   }
   const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
   if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
      fprintf(stderr, "%s: no ES3 context (egl error 0x%x)\n", name, eglGetError());
      return 3;
   }
   fprintf(stderr, "%s: %s / %s\n", name, (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION));

   glGenFramebuffers(1, &fbo);
   prog = glCreateProgram();
   glAttachShader(prog, compile(GL_VERTEX_SHADER, "#version 300 es\nvoid main() { vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }"));
   glAttachShader(prog, compile(GL_FRAGMENT_SHADER, "#version 300 es\nprecision highp float; precision highp int; uniform highp sampler2D t; uniform ivec2 size; out vec4 o;\n"
                                                    "void main() { o = texelFetch(t, ivec2(gl_FragCoord.xy), 0); }"));
   glLinkProgram(prog);
   glUseProgram(prog);
   u_size = glGetUniformLocation(prog, "size");
   glUniform1i(glGetUniformLocation(prog, "t"), 0);

   /* the frame sizes of a video player: 16:9 and 4:3, odd chroma, a width that is not a multiple of 4; strides as a decoder pads them (to 16, 32, 64) or the plain width */
   static const struct { int w, h; } sizes[] = {{640, 360}, {854, 480}, {426, 240}, {1280, 720}, {480, 270}, {1000, 562}, {320, 180}, {1920, 1080}};
   for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
      const int w = sizes[i].w, h = sizes[i].h;
      const int pad16 = (w + 15) & ~15, pad64 = (w + 63) & ~63;
      run_case("plain", I420, NULL, w, h, 0, 4, 0, 0, false, false, frames);
      run_case("rowlen-pad16", I420, NULL, w, h, pad16, 4, 0, 0, false, false, frames);
      run_case("rowlen-pad64-sub", I420, NULL, w, h, pad64, 1, 0, 0, false, true, frames);
      run_case("rowlen-pad64-pbo", I420, NULL, w, h, pad64, 4, 0, 0, true, true, frames);
      run_case("rowlen-pad16-nv12", NV12, NULL, w, h, pad16, 1, 0, 0, false, true, frames);
      run_case("rowlen-pad64-skip", I420, NULL, w, h, pad64 + 8, 1, 8, 4, false, true, frames);
      const struct fmt *conv[] = {&F_RGBA8, &F_BGRA8, &F_565, &F_R16};
      for (unsigned k = 0; k < 4; k++) {
         run_case("conv-plain", SINGLE, conv[k], w, h, 0, 4, 0, 0, false, false, frames);
         run_case("conv-rowlen-pad16-pbo", SINGLE, conv[k], w, h, pad16, 4, 0, 0, true, true, frames);
         run_case("conv-rowlen-pad64-sub", SINGLE, conv[k], w, h, pad64, 1, 0, 0, false, true, frames);
      }
   }
   printf("RESULT name=%s cases=%u skipped=%u mismatches=%u\n", name, total_cases, total_skipped, total_mismatches);
   return total_mismatches ? 1 : 0;
}
