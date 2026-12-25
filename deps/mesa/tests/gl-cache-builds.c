/* SPDX-License-Identifier: MIT */
/* The GL side of deps/mesa/tests/gl-cache-builds.sh (EGL surfaceless, GLES 3): one program, its binary, its colour.
 *
 *   gl-cache-builds save FILE    links the program and writes its binary
 *   gl-cache-builds load FILE    gives FILE to the driver, then links the program itself.  Prints "stored=taken|refused compiled=same|other": whether the driver took FILE, and whether
 *                                what it compiles is what FILE holds (all but the 36 bytes that name the driver)
 * Exit status 0 when every program it could draw with has the right colour. */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NAME_BYTES 36      /* the format and the hash of the driver */

static void die(const char *what)
{
   fprintf(stderr, "gl-cache-builds: %s\n", what);
   exit(2);
}

static void attach(GLuint program, GLenum type, const char *glsl)
{
   GLuint shader = glCreateShader(type);
   glShaderSource(shader, 1, &glsl, NULL);
   glCompileShader(shader);
   glAttachShader(program, shader);
}

static void draws_right(GLuint program)
{
   GLubyte px[4];
   glUseProgram(program);
   glUniform1f(glGetUniformLocation(program, "t"), 0.5f);
   glClearColor(1, 1, 1, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLES, 0, 3);
   glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   if (px[0] || abs(px[1] - 128) > 2 || px[2] != 255 || glGetError())
      die("a wrong colour");
}

int main(int argc, char **argv)
{
   if (argc != 3)
      die("usage: gl-cache-builds save|load FILE");
   const EGLint attributes[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
   EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (!eglInitialize(display, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API))
      die("no EGL");
   EGLContext context = eglCreateContext(display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attributes);
   if (!eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context))
      die("no context");
   GLuint texture, framebuffer, array;
   glGenTextures(1, &texture);
   glBindTexture(GL_TEXTURE_2D, texture);
   glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 16, 16);
   glGenFramebuffers(1, &framebuffer);
   glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
   glGenVertexArrays(1, &array);
   glBindVertexArray(array);
   glViewport(0, 0, 16, 16);

   GLuint program = glCreateProgram();
   attach(program, GL_VERTEX_SHADER, "#version 300 es\nout highp vec2 at;\nvoid main() { at = vec2(gl_VertexID & 1, gl_VertexID >> 1) * 4.0 - 1.0; gl_Position = vec4(at, 0.0, 1.0); }\n");
   attach(program, GL_FRAGMENT_SHADER, "#version 300 es\nprecision highp float;\nuniform float t;\nin vec2 at;\nout vec4 colour;\n"
                                       "void main() { colour = mix(vec4(0.0, 0.0, 1.0, 1.0), vec4(0.0, 1.0, 1.0, 1.0), clamp(t + at.x * 0.0001, 0.0, 1.0)); }\n");
   glProgramParameteri(program, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
   glLinkProgram(program);
   GLint linked = 0, size = 0;
   glGetProgramiv(program, GL_LINK_STATUS, &linked);
   glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &size);
   if (!linked || size <= NAME_BYTES)
      die("no program binary");
   char *binary = malloc(size);
   GLenum format;
   glGetProgramBinary(program, size, &size, &format, binary);
   draws_right(program);

   FILE *file = fopen(argv[2], strcmp(argv[1], "save") ? "rb" : "wb");
   if (!file)
      die("the file");
   if (!strcmp(argv[1], "save"))
      return fwrite(binary, 1, size, file) == (size_t)size && !fclose(file) ? 0 : 2;

   static char stored[1 << 20];
   const GLint stored_size = fread(stored, 1, sizeof(stored), file);
   GLuint loaded = glCreateProgram();
   glProgramBinary(loaded, format, stored, stored_size);
   while (glGetError())
      ;
   glGetProgramiv(loaded, GL_LINK_STATUS, &linked);
   if (linked)
      draws_right(loaded);
   printf("stored=%s compiled=%s\n", linked ? "taken" : "refused",
          stored_size == size && !memcmp(stored + NAME_BYTES, binary + NAME_BYTES, size - NAME_BYTES) ? "same" : "other");
   return 0;
}
