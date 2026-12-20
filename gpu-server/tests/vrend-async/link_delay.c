/* SPDX-License-Identifier: MIT */
/* LD_PRELOAD for gpud-host (tests/vrend-async): makes one program's compile and link slow, the way a big game's are.
 *
 * libepoxy's entry points are function pointers (epoxy_glLinkProgram, ...) that the dispatcher overwrites with the driver's function at the first call; this library puts its
 * own function there before the first call, so it sees exactly the glCompileShader and glLinkProgram calls vrend makes, on whatever thread makes them.  A shader (or a
 * program whose shaders) holds the text "7654321" (client.c's second program: the number survives guest Mesa's TGSI and vrend's GLSL) spends PS5WL_TEST_COMPILE_MS (default 600)
 * in glCompileShader and PS5WL_TEST_LINK_MS (default 2000) in glLinkProgram (the driver's work is done at once, the call then stays for the rest of its time).
 * PS5WL_TEST_LINK_LOG (a file) gets one line "KIND t tid" per event (CLOCK_MONOTONIC ns, thread): B / E a slow link starts / ends, CB / CE a slow compile starts / ends. */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef void (*link_fn)(GLuint);
typedef void (*attached_fn)(GLuint, GLsizei, GLsizei *, GLuint *);
typedef void (*source_fn)(GLuint, GLsizei, GLsizei *, char *);

static link_fn real_link, real_compile;
static attached_fn real_attached;
static source_fn real_source;
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *log_file;
static long link_ms = 2000, compile_ms = 600;

static unsigned long long now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}

static void note(const char *kind)
{
   pthread_mutex_lock(&log_lock);
   if (log_file) {
      fprintf(log_file, "%s %llu %ld\n", kind, now_ns(), (long)syscall(SYS_gettid));
      fflush(log_file);
   }
   pthread_mutex_unlock(&log_lock);
}

static void resolve(void)
{
   if (!real_link) {
      real_attached = (attached_fn)eglGetProcAddress("glGetAttachedShaders");
      real_source = (source_fn)eglGetProcAddress("glGetShaderSource");
      real_compile = (link_fn)eglGetProcAddress("glCompileShader");
      real_link = (link_fn)eglGetProcAddress("glLinkProgram");
   }
}

static int shader_is_slow(GLuint shader)
{
   char src[65536];
   GLsizei len = 0;
   real_source(shader, sizeof(src) - 1, &len, src);
   src[len] = 0;
   return strstr(src, "7654321") != NULL;
}

static int program_is_slow(GLuint program)
{
   GLuint shaders[8];
   GLsizei n = 0;
   real_attached(program, 8, &n, shaders);
   for (GLsizei i = 0; i < n; i++) {
      if (shader_is_slow(shaders[i]))
         return 1;
   }
   return 0;
}

/* The call does its work at once and then stays in the driver for the rest of its time, which is what a long compile or link is to its caller: a worker that has not waited for what
 * the call needs gets the driver's answer for it (a link that starts before the compile it needs is over fails). */
static void slow_link(GLuint program)
{
   resolve();
   const int slow = program_is_slow(program);
   if (slow)
      note("B");
   real_link(program);
   if (slow) {
      usleep((useconds_t)link_ms * 1000);
      note("E");
   }
}

static void slow_compile(GLuint shader)
{
   resolve();
   const int slow = shader_is_slow(shader);
   if (slow)
      note("CB");
   real_compile(shader);
   if (slow) {
      usleep((useconds_t)compile_ms * 1000);
      note("CE");
   }
}

__attribute__((constructor)) static void install(void)
{
   const char *log = getenv("PS5WL_TEST_LINK_LOG");
   if (log)
      log_file = fopen(log, "w");
   if (getenv("PS5WL_TEST_LINK_MS"))
      link_ms = atol(getenv("PS5WL_TEST_LINK_MS"));
   if (getenv("PS5WL_TEST_COMPILE_MS"))
      compile_ms = atol(getenv("PS5WL_TEST_COMPILE_MS"));
   link_fn *link_slot = (link_fn *)dlsym(RTLD_DEFAULT, "epoxy_glLinkProgram");
   link_fn *compile_slot = (link_fn *)dlsym(RTLD_DEFAULT, "epoxy_glCompileShader");
   if (link_slot && compile_slot) {
      *link_slot = slow_link;
      *compile_slot = slow_compile;
   } else {
      fprintf(stderr, "link_delay: epoxy_glLinkProgram / epoxy_glCompileShader not found\n");
   }
}

/* The program binaries' directory is slow to walk, as the console's is (a thousand slot files of the first layout to remove): lstat and unlink of a file under ".../vrend-programs/" take
 * PS5WL_TEST_SCAN_MS (default 0) each. */
static long scan_ms = -1;

static void scan_delay(const char *path)
{
   if (scan_ms < 0) {
      const char *value = getenv("PS5WL_TEST_SCAN_MS");
      scan_ms = value ? atol(value) : 0;
   }
   if (scan_ms > 0 && path && strstr(path, "/vrend-programs/"))
      usleep((useconds_t)scan_ms * 1000);
}

int lstat(const char *path, struct stat *st)
{
   static int (*real)(const char *, struct stat *);
   if (!real)
      real = (int (*)(const char *, struct stat *))dlsym(RTLD_NEXT, "lstat");
   scan_delay(path);
   return real(path, st);
}

int unlink(const char *path)
{
   static int (*real)(const char *);
   if (!real)
      real = (int (*)(const char *))dlsym(RTLD_NEXT, "unlink");
   scan_delay(path);
   return real(path);
}
