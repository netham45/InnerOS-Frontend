/* SPDX-License-Identifier: MIT */
/* LD_PRELOAD for gpud-host (tests/vrend-wait --on state): a GL call vrend makes while it decodes one client's command stream blocks for seconds, the way a call into a driver that sleeps on
 * an allocator's mutex does (the 2026-12-20 stalls: a GL worker asleep 3-17 s inside the SDK allocator while holding gpud's renderer lock).
 *
 * libepoxy's entry points are function pointers (epoxy_glBlendColor) that the dispatcher overwrites with the driver's function at the first call; this library puts its own there before
 * the first call, so it sees exactly the calls vrend makes, on whatever thread makes them.  glBlendColor(0.4375, 0.5, 0.8125, 1) is client A's marker (client.c kind "blend"): vrend
 * calls glBlendColor when it decodes the guest's SET_BLEND_COLOR, in the middle of the stream's decode, not in a span that lends the renderer lock.  The first PS5WL_TEST_WAIT_COUNT such
 * calls after PS5WL_TEST_WAIT_ARM exists sleep PS5WL_TEST_WAIT_MS:
 *   PS5WL_TEST_WAIT_MODE   blind (default here): the sleep knows nothing of the renderer lock; coop: it goes through ps5wl_gpud_renderer_wait_begin/_end (what RADV's long sync wait does);
 *                          control: the hooks are used and the lock is taken back, the sleep holds it
 *   PS5WL_TEST_WAIT_LOG    one line per pause: "<begin_ns> <end_ns> <released by the hook> 0 <lock held at the call> <guest request thread>"
 * The thread's state comes from gpud-host's exported ps5wl_gpud_test_lock_state(). */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef void (*blend_fn)(GLfloat, GLfloat, GLfloat, GLfloat);

static blend_fn real_blend;
static atomic_uint paused;

static unsigned long long now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}

static unsigned long long env_u64(const char *name, unsigned long long def)
{
   const char *v = getenv(name);
   return v && *v ? strtoull(v, NULL, 0) : def;
}

static void pause_here(const char *what)
{
   static void *(*begin)(void);
   static void (*end)(void *);
   static int (*lock_state)(void);
   const char *arm = getenv("PS5WL_TEST_WAIT_ARM");
   if (!begin) {
      begin = (void *(*)(void))dlsym(RTLD_DEFAULT, "ps5wl_gpud_renderer_wait_begin");
      end = (void (*)(void *))dlsym(RTLD_DEFAULT, "ps5wl_gpud_renderer_wait_end");
      lock_state = (int (*)(void))dlsym(RTLD_DEFAULT, "ps5wl_gpud_test_lock_state");
   }
   if ((!arm || access(arm, F_OK) == 0) && atomic_load(&paused) < env_u64("PS5WL_TEST_WAIT_COUNT", 1) && atomic_fetch_add(&paused, 1) < env_u64("PS5WL_TEST_WAIT_COUNT", 1)) {
      const char *mode = getenv("PS5WL_TEST_WAIT_MODE");
      const bool blind = !mode || !strcmp(mode, "blind"), control = mode && !strcmp(mode, "control");
      const int state = lock_state ? lock_state() : 0;
      void *token = !blind && begin ? begin() : NULL;
      const bool released = token != NULL;
      if (control && token) {
         end(token);
         token = NULL;
      }
      const unsigned long long t0 = now_ns();
      usleep((useconds_t)(env_u64("PS5WL_TEST_WAIT_MS", 1500) * 1000));
      const unsigned long long t1 = now_ns();
      if (token)
         end(token);
      const char *log = getenv("PS5WL_TEST_WAIT_LOG");
      FILE *f = log ? fopen(log, "a") : NULL;
      if (f) {
         fprintf(f, "%llu %llu %d 0 %d %d\n", t0, t1, released && !control, state & 1, (state & 2) != 0);
         fclose(f);
      }
      fprintf(stderr, "state-delay: paused %s for %llu ms, mode %s, lock held at the call: %d, released by the hook: %d\n", what, (t1 - t0) / 1000000, mode ? mode : "blind", state & 1,
              released && !control);
   }
}

static void slow_blend(GLfloat r, GLfloat g, GLfloat b, GLfloat a)
{
   if (!real_blend)
      real_blend = (blend_fn)eglGetProcAddress("glBlendColor");
   if (r == 0.4375f && g == 0.5f && b == 0.8125f && a == 1.0f) {
      pause_here("glBlendColor");
   }
   real_blend(r, g, b, a);
}

__attribute__((constructor)) static void install(void)
{
   blend_fn *slot = (blend_fn *)dlsym(RTLD_DEFAULT, "epoxy_glBlendColor");
   if (slot)
      *slot = slow_blend;
   else
      fprintf(stderr, "state_delay: epoxy_glBlendColor not found\n");
}
