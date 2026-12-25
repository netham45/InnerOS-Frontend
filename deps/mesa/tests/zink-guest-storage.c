/* SPDX-License-Identifier: MIT */
/* Patch 0198 host test: a Zink resource's memory is the guest storage the GPU server hands over (ps5wl_storage_take), and a size probe
 * (ps5wl_storage_probe) reports what such an import needs and allocates nothing. This program is the "server": it exports both functions, as
 * gpud does, and drives Zink (on lavapipe) through OpenGL ES on a surfaceless EGL display.
 *   1. probe: a 300x200 RGBA8 texture is created while a probe runs: the probe is answered once (whole 4 KiB+ pages, a power-of-two alignment
 *      at least the host-import alignment), the texture gets no memory (GL_OUT_OF_MEMORY), and a texture created afterwards is normal;
 *   2. take: the same shape is created on storage the program allocated: it is consumed once, the texture renders (a clear through an FBO),
 *      and the pixels are in the program's storage, where the server (and the guest behind it) sees them;
 *   3. storage too small for the resource fails the texture, it is never written;
 *   4. a texture created with nothing handed over takes neither;
 *   5. a texture on storage, first used as a storage image (a compute shader's imageStore), still writes the storage: Zink does not
 *      replace its backing object (which would hold the texture twice, the guest's pages unused);
 *   6. Zink's cache of freed buffers keeps at most 64 MiB: 256 MiB of buffers deleted gives the memory back.
 *   7. (patch 0205) a scanout texture on storage in several physical pieces is exported by the storage's address, one on a single extent by
 *      that extent, one on Zink's own memory in pieces is refused; the ticket keeps the export usable after the texture is deleted.
 *   8. (patch 0215) a texture over a guest program's linear image, as gpud makes one for every Vulkan window: linear rows in no more than
 *      the image's own pages, its layout answered, its pixels there without a write; a tiled texture on storage has no layout to give.
 *
 * Build and run against a Linux build of the patched tree with Zink and lavapipe (BUILD: -Dgallium-drivers=zink -Dvulkan-drivers=swrast -Degl=enabled
 * -Dgles2=enabled -Dplatforms= -Dc_args=-DPS5WL_PS5_SCANOUT=1 -Dcpp_args=-DPS5WL_PS5_SCANOUT=1 -Db_ndebug=true; with assertions Zink's
 * software path trips upstream's driconf table), e.g. on kvmhost:
 *   gcc -std=gnu11 -O1 -g -Wall -Werror -rdynamic -I MESA/include deps/mesa/tests/zink-guest-storage.c -o zink-guest-storage \
 *       -L BUILD/src/egl -L BUILD/src/mesa/glapi/es2api -lEGL -lGLESv2
 *   LD_LIBRARY_PATH=BUILD/src/egl:BUILD/src/mesa/glapi/es2api:BUILD/src/gallium/targets/dri GALLIUM_DRIVER=zink LIBGL_ALWAYS_SOFTWARE=1 \
 *       VK_DRIVER_FILES=BUILD/src/gallium/targets/lavapipe/lvp_devenv_icd.x86_64.json ./zink-guest-storage
 */
#define EGL_EGLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl31.h>
#include <GL/mesa_glinterop.h>
#include <dlfcn.h>
#include <malloc.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

/* ---- the server's side (gpu-server/include/ps5wl_gpu_guest.h): one-shot, per thread ---- */
static _Thread_local int probe_running, probe_calls, take_calls;
static _Thread_local uint64_t probe_bytes, probe_alignment;
static _Thread_local void *storage;
static _Thread_local uint64_t storage_bytes;

__attribute__((visibility("default"))) int
ps5wl_storage_probe(uint64_t required_bytes, uint64_t alignment)
{
   probe_calls++;
   if (!probe_running)
      return 0;
   probe_running = 0;
   probe_bytes = required_bytes;
   probe_alignment = alignment;
   return 1;
}

__attribute__((visibility("default"))) int
ps5wl_storage_take(void **va, uint64_t *bytes)
{
   take_calls++;
   if (!storage)
      return 0;
   *va = storage;
   *bytes = storage_bytes;
   storage = NULL;
   return 1;
}

/* gpud's scanout hint and RADV's query for the one physical extent behind a VkDeviceMemory. */
static bool scanout_wanted, one_extent;
#define EXTENT_PHYSICAL UINT64_C(0x123400000)

__attribute__((visibility("default"))) int
ps5wl_scanout_wanted(void)
{
   return scanout_wanted;
}

__attribute__((visibility("default"))) int
ps5wl_radv_memory_direct(void *memory, uint64_t *physical, uint64_t *size)
{
   (void)memory;
   if (!one_extent)
      return -1;
   *physical = EXTENT_PHYSICAL;
   *size = 1 << 20;
   return 0;
}

struct scanout_export {
   uint32_t words[23];
   void *ticket;
};

static uint64_t
word64(const uint32_t *words)
{
   return (uint64_t)words[1] << 32 | words[0];
}

static struct scanout_export
export_scanout(GLuint tex)
{
   struct scanout_export payload = {0};
   struct mesa_glinterop_export_in in = {
      .version = MESA_GLINTEROP_EXPORT_IN_VERSION, .target = GL_TEXTURE_2D, .obj = tex, .access = MESA_GLINTEROP_ACCESS_READ_ONLY,
      .out_driver_data_size = sizeof(payload), .out_driver_data = &payload,
   };
   struct mesa_glinterop_export_out out = {.version = MESA_GLINTEROP_EXPORT_OUT_VERSION};
   PFNMESAGLINTEROPEGLEXPORTOBJECTPROC export_object =
      (PFNMESAGLINTEROPEGLEXPORTOBJECTPROC)eglGetProcAddress("eglGLInteropExportObjectMESA");
   CHECK(export_object != NULL);
   if (export_object) {
      CHECK(export_object(eglGetCurrentDisplay(), eglGetCurrentContext(), &in, &out) == MESA_GLINTEROP_SUCCESS);
      CHECK(out.out_driver_data_written == sizeof(payload));
   }
   return payload;
}

/* gpud's question about its texture over a guest program's image (vrend_venus_linear_query); false: no answer. */
struct linear_query {
   uint64_t magic;
   uint64_t offset, row_pitch, size, allocation_offset;
   uint32_t format, tiling, usage, flags, target, width, height;
};

static bool
linear_layout(GLuint tex, struct linear_query *query)
{
   *query = (struct linear_query){.magic = UINT64_C(0x56454e55534c494e)};
   struct mesa_glinterop_export_in in = {
      .version = MESA_GLINTEROP_EXPORT_IN_VERSION, .target = GL_TEXTURE_2D, .obj = tex, .access = MESA_GLINTEROP_ACCESS_READ_ONLY,
      .out_driver_data_size = sizeof(*query), .out_driver_data = query,
   };
   struct mesa_glinterop_export_out out = {.version = MESA_GLINTEROP_EXPORT_OUT_VERSION, .dmabuf_fd = -1};
   PFNMESAGLINTEROPEGLEXPORTOBJECTPROC export_object =
      (PFNMESAGLINTEROPEGLEXPORTOBJECTPROC)eglGetProcAddress("eglGLInteropExportObjectMESA");
   return export_object && export_object(eglGetCurrentDisplay(), eglGetCurrentContext(), &in, &out) == MESA_GLINTEROP_SUCCESS &&
          out.out_driver_data_written == sizeof(*query);
}

static GLuint
texture(int width, int height)
{
   GLuint tex;
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, width, height);
   return tex;
}

/* Renders a clear into the texture and waits for it; GL_FRAMEBUFFER_COMPLETE or the GL error. */
static GLenum
clear(GLuint tex, float r, float g, float b, float a)
{
   GLuint fb;
   glGenFramebuffers(1, &fb);
   glBindFramebuffer(GL_FRAMEBUFFER, fb);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
   const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
   if (status == GL_FRAMEBUFFER_COMPLETE) {
      glClearColor(r, g, b, a);
      glClear(GL_COLOR_BUFFER_BIT);
      glFinish();
   }
   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   glDeleteFramebuffers(1, &fb);
   return status;
}

/* Writes red into every pixel of the texture with a compute shader's imageStore and waits for it; false: the shader did not build. */
static int
store_red(GLuint tex, int width, int height)
{
   static const char *const source = "#version 310 es\n"
                                      "layout(local_size_x = 8, local_size_y = 8) in;\n"
                                      "layout(rgba8, binding = 0) writeonly uniform highp image2D image;\n"
                                      "void main() { imageStore(image, ivec2(gl_GlobalInvocationID.xy), vec4(1.0, 0.0, 0.0, 1.0)); }\n";
   const GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
   glShaderSource(shader, 1, &source, NULL);
   glCompileShader(shader);
   const GLuint program = glCreateProgram();
   glAttachShader(program, shader);
   glLinkProgram(program);
   GLint linked = 0;
   glGetProgramiv(program, GL_LINK_STATUS, &linked);
   if (linked) {
      glUseProgram(program);
      glBindImageTexture(0, tex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
      glDispatchCompute((GLuint)(width + 7) / 8, (GLuint)(height + 7) / 8, 1);
      glMemoryBarrier(GL_ALL_BARRIER_BITS);
      glFinish();
      glUseProgram(0);
   }
   glDeleteProgram(program);
   glDeleteShader(shader);
   return linked;
}

/* The process's resident bytes. */
static uint64_t
resident_bytes(void)
{
   unsigned long pages = 0, resident = 0;
   FILE *const f = fopen("/proc/self/statm", "r");
   if (f) {
      if (fscanf(f, "%lu %lu", &pages, &resident) != 2)
         resident = 0;
      fclose(f);
   }
   return (uint64_t)resident * 4096;
}

static uint64_t
count_pixel(const uint8_t *bytes, uint64_t size, const uint8_t pixel[4])
{
   uint64_t n = 0;
   for (uint64_t i = 0; i + 4 <= size; i += 4)
      n += !memcmp(bytes + i, pixel, 4);
   return n;
}

int
main(void)
{
   /* Every allocation of 1 MiB or more is its own mapping, given back to the system when freed (part 6 reads resident memory). */
   mallopt(M_MMAP_THRESHOLD, 1 << 20);
   EGLDisplay dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
   EGLint major, minor;
   if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &major, &minor)) {
      printf("FAIL: no surfaceless EGL display\n");
      return 1;
   }
   const EGLint config_attribs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
   EGLConfig config;
   EGLint configs = 0;
   eglChooseConfig(dpy, config_attribs, &config, 1, &configs);
   eglBindAPI(EGL_OPENGL_ES_API);
   const EGLint context_attribs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 1, EGL_NONE};
   EGLContext ctx = eglCreateContext(dpy, configs ? config : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, context_attribs);
   if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
      printf("FAIL: no GLES 3.1 context\n");
      return 1;
   }
   printf("renderer: %s\n", (const char *)glGetString(GL_RENDERER));
   CHECK(strstr((const char *)glGetString(GL_RENDERER), "zink") != NULL);
   while (glGetError() != GL_NO_ERROR)
      ;

   const int width = 300, height = 200;
   const uint64_t pixels_bytes = (uint64_t)width * height * 4;

   /* 1. the probe */
   probe_running = 1;
   probe_calls = take_calls = 0;
   GLuint probed = texture(width, height);
   CHECK(glGetError() == GL_OUT_OF_MEMORY);              /* nothing was allocated for it */
   CHECK(!probe_running && probe_calls == 1 && take_calls == 1);
   CHECK(probe_bytes >= pixels_bytes && probe_bytes % 4096 == 0);
   CHECK(probe_alignment >= 4096 && !(probe_alignment & (probe_alignment - 1)) && probe_alignment < probe_bytes);
   printf("probe: %ux%u RGBA8 needs %llu bytes aligned to %llu\n", width, height, (unsigned long long)probe_bytes,
          (unsigned long long)probe_alignment);
   glDeleteTextures(1, &probed);
   GLuint after = texture(width, height);                   /* the probe was one-shot */
   CHECK(glGetError() == GL_NO_ERROR);
   CHECK(clear(after, 1, 0, 0, 1) == GL_FRAMEBUFFER_COMPLETE);
   glDeleteTextures(1, &after);

   /* 2. the take: the texture is the program's storage */
   uint8_t *const guest = aligned_alloc(probe_alignment, probe_bytes);
   memset(guest, 0x5a, probe_bytes);
   storage = guest;
   storage_bytes = probe_bytes;
   probe_calls = take_calls = 0;
   GLuint taken = texture(width, height);
   CHECK(glGetError() == GL_NO_ERROR);
   CHECK(storage == NULL && take_calls == 1 && probe_calls == 0);     /* consumed, and no probe for an import */
   CHECK(clear(taken, 0.0f, 1.0f, 0.0f, 1.0f) == GL_FRAMEBUFFER_COMPLETE);
   CHECK(glGetError() == GL_NO_ERROR);
   const uint8_t green[4] = {0, 255, 0, 255};
   const uint64_t green_pixels = count_pixel(guest, probe_bytes, green);
   printf("take: %llu of %d pixels green in the storage\n", (unsigned long long)green_pixels, width * height);
   CHECK(green_pixels == (uint64_t)width * height);
   glDeleteTextures(1, &taken);
   glFinish();

   /* 3. storage too small for the resource */
   uint8_t *const small = aligned_alloc(probe_alignment, probe_alignment);
   memset(small, 0x5a, probe_alignment);
   storage = small;
   storage_bytes = probe_alignment;
   GLuint refused = texture(width, height);
   CHECK(glGetError() == GL_OUT_OF_MEMORY);
   CHECK(storage == NULL);
   CHECK(count_pixel(small, probe_alignment, (const uint8_t[4]){0x5a, 0x5a, 0x5a, 0x5a}) == probe_alignment / 4);
   glDeleteTextures(1, &refused);

   /* 4. nothing handed over: an ordinary texture */
   probe_calls = take_calls = 0;
   GLuint plain = texture(width, height);
   CHECK(glGetError() == GL_NO_ERROR && take_calls == 1 && probe_calls == 1);
   CHECK(clear(plain, 0, 0, 1, 1) == GL_FRAMEBUFFER_COMPLETE);
   CHECK(count_pixel(guest, probe_bytes, green) == green_pixels);        /* the old storage is not reused */
   glDeleteTextures(1, &plain);

   /* 5. a texture on storage, first used as a storage image */
   uint8_t *const image_storage = aligned_alloc(probe_alignment, probe_bytes);
   memset(image_storage, 0x5a, probe_bytes);
   storage = image_storage;
   storage_bytes = probe_bytes;
   take_calls = 0;
   GLuint stored = texture(width, height);
   CHECK(glGetError() == GL_NO_ERROR && storage == NULL && take_calls == 1);
   CHECK(clear(stored, 0.0f, 1.0f, 0.0f, 1.0f) == GL_FRAMEBUFFER_COMPLETE);
   CHECK(store_red(stored, width, height));
   CHECK(glGetError() == GL_NO_ERROR);
   const uint8_t red[4] = {255, 0, 0, 255};
   const uint64_t red_pixels = count_pixel(image_storage, probe_bytes, red);
   printf("storage image: %llu of %d pixels red in the storage\n", (unsigned long long)red_pixels, width * height);
   CHECK(red_pixels == (uint64_t)width * height);
   glDeleteTextures(1, &stored);
   glFinish();

   /* 6. 256 MiB of buffers, deleted */
   enum { BUFFERS = 32, BUFFER_BYTES = 8 << 20 };
   uint8_t *const data = calloc(1, BUFFER_BYTES);
   GLuint buffers[BUFFERS];
   const uint64_t before = resident_bytes();
   glGenBuffers(BUFFERS, buffers);
   for (int i = 0; i < BUFFERS; i++) {
      glBindBuffer(GL_ARRAY_BUFFER, buffers[i]);
      glBufferData(GL_ARRAY_BUFFER, BUFFER_BYTES, data, GL_DYNAMIC_DRAW);
   }
   glFinish();
   const uint64_t holding = resident_bytes();
   glBindBuffer(GL_ARRAY_BUFFER, 0);
   glDeleteBuffers(BUFFERS, buffers);
   glFinish();
   glFinish();
   const uint64_t after_delete = resident_bytes();
   free(data);
   printf("buffers: %llu MiB resident with 256 MiB of buffers, %llu MiB once deleted (%llu MiB before)\n",
          (unsigned long long)(holding >> 20), (unsigned long long)(after_delete >> 20), (unsigned long long)(before >> 20));
   CHECK(holding >= before + (192u << 20));                               /* the buffers were really resident */
   CHECK(after_delete <= before + (80u << 20));                           /* at most 64 MiB cached, and some slack */

   /* 7. scanout exports */
   void (*const release)(void *) = (void (*)(void *))dlsym(RTLD_DEFAULT, "ps5wl_mesa_scanout_release");
   CHECK(release != NULL);                                                /* built with PS5WL_PS5_SCANOUT */
   if (release) {
      uint8_t *const screen = aligned_alloc(probe_alignment, probe_bytes);
      memset(screen, 0x5a, probe_bytes);
      scanout_wanted = true;
      storage = screen;
      storage_bytes = probe_bytes;
      GLuint shown = texture(width, height);
      struct scanout_export pieces = export_scanout(shown);
      CHECK(storage == NULL);
      CHECK(pieces.ticket != NULL && pieces.words[22] == 8);
      CHECK(word64(pieces.words) == (uintptr_t)screen && word64(pieces.words + 2) == probe_bytes);
      CHECK(pieces.words[5] == (uint32_t)width && pieces.words[6] == (uint32_t)height && pieces.words[14] == 0);
      CHECK(pieces.words[4] && (uintptr_t)screen % pieces.words[4] == 0);
      one_extent = true;
      struct scanout_export extent = export_scanout(shown);
      CHECK(extent.ticket != NULL && extent.words[22] == 1);
      CHECK(word64(extent.words) == EXTENT_PHYSICAL && word64(extent.words + 2) == 1 << 20);
      one_extent = false;
      GLuint own = texture(width, height);
      struct scanout_export refused_own = export_scanout(own);
      CHECK(refused_own.ticket == NULL && refused_own.words[1] == 0x4);
      scanout_wanted = false;
      CHECK(clear(shown, 0.0f, 1.0f, 0.0f, 1.0f) == GL_FRAMEBUFFER_COMPLETE);
      glDeleteTextures(1, &shown);
      glDeleteTextures(1, &own);
      glFinish();
      CHECK(count_pixel(screen, probe_bytes, green) == (uint64_t)width * height);
      if (pieces.ticket)
         release(pieces.ticket);
      if (extent.ticket)
         release(extent.ticket);
      free(screen);
   }

   /* 8. a guest program's linear image: 704x500 at 4 bytes a pixel (rows of a pitch every driver keeps), in whole 16 KiB units as the guest gives them */
   {
      const int w = 704, h = 500;
      static const struct { GLenum internal, format, type; uint32_t vk; } formats[] = {
         {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 37 /* R8G8B8A8_UNORM */},
         {GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, 64 /* A2B10G10R10_UNORM_PACK32 */},
      };
      for (unsigned f = 0; f < 2; f++) {
         const uint64_t bytes = ((uint64_t)w * 4 * h + 0x3fff) & ~UINT64_C(0x3fff);
         uint32_t *const image = aligned_alloc(0x10000, (bytes + 0xffff) & ~UINT64_C(0xffff));
         for (int i = 0; i < w * h; i++)
            image[i] = 0xff000000u | (uint32_t)i;
         GLuint tex;
         glGenTextures(1, &tex);
         glBindTexture(GL_TEXTURE_2D, tex);
         glTexParameteri(GL_TEXTURE_2D, 0x9580 /* GL_TEXTURE_TILING_EXT */, 0x9585 /* GL_LINEAR_TILING_EXT */);
         storage = image;
         storage_bytes = bytes;
         glTexStorage2D(GL_TEXTURE_2D, 1, formats[f].internal, w, h);
         CHECK(glGetError() == GL_NO_ERROR && storage == NULL);
         struct linear_query layout;
         CHECK(linear_layout(tex, &layout));
         CHECK(layout.offset == 0 && layout.allocation_offset == 0 && layout.row_pitch == (uint64_t)w * 4);
         CHECK(layout.size >= (uint64_t)w * 4 * h && layout.size <= bytes);
         CHECK(layout.format == formats[f].vk && layout.tiling == 1 && (layout.usage & 4 /* SAMPLED */));
         CHECK(layout.width == (uint32_t)w && layout.height == (uint32_t)h);
         uint32_t *const back = calloc((size_t)w * h, 4);
         GLuint fb;
         glGenFramebuffers(1, &fb);
         glBindFramebuffer(GL_FRAMEBUFFER, fb);
         glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
         glReadPixels(0, 0, w, h, formats[f].format, formats[f].type, back);
         CHECK(glGetError() == GL_NO_ERROR);
         int same = 0;
         for (int i = 0; i < w * h; i++)
            same += back[i] == (0xff000000u | (uint32_t)i);
         printf("linear image: %d of %d pixels read back through the texture\n", same, w * h);
         CHECK(same == w * h);
         glBindFramebuffer(GL_FRAMEBUFFER, 0);
         glDeleteFramebuffers(1, &fb);
         glDeleteTextures(1, &tex);
         glFinish();
         free(back);
         free(image);
      }
      storage = guest;
      storage_bytes = probe_bytes;
      GLuint tiled = texture(width, height);
      struct linear_query none;
      CHECK(glGetError() == GL_NO_ERROR && !linear_layout(tiled, &none));
      glDeleteTextures(1, &tiled);
      glFinish();
   }

   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroyContext(dpy, ctx);
   eglTerminate(dpy);
   free(guest);
   free(small);
   free(image_storage);
   printf("zink guest storage: %d checks, %d failed\n", checks, failures);
   return failures != 0;
}
