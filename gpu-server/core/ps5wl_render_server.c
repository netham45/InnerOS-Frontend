#include "ps5wl_render_server.h"

#include <getopt.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "render_context.h"
#include "render_server.h"

static pthread_once_t log_once = PTHREAD_ONCE_INIT;
/* Published only after a stock context worker returns from its Vulkan and
 * fence teardown. The completion count is monotonic across sessions. */
static atomic_uint_fast64_t worker_finalizations;

void ps5wl_render_worker_finished(void)
{
   atomic_fetch_add_explicit(&worker_finalizations, 1, memory_order_release);
}

uint64_t ps5wl_render_worker_finished_count(void)
{
   return atomic_load_explicit(&worker_finalizations, memory_order_acquire);
}


static void log_init_once(void)
{
   render_log_init();
}

struct run {
   int socket_fd;
   bool ok;
   atomic_bool done;
};

static pthread_mutex_t start_lock = PTHREAD_MUTEX_INITIALIZER;

static void *run_main(void *arg)
{
   struct run *run = arg;
   char socket_arg[32];
   snprintf(socket_arg, sizeof(socket_arg), "--socket-fd=%d", run->socket_fd);
   char program[] = "virgl_render_server";
   char *argv[] = {program, socket_arg, NULL};

   struct render_context_args ctx_args;
   memset(&ctx_args, 0, sizeof(ctx_args));
   /* A thread worker never forks: ctx_args stays invalid and render_server_main returns only when the server ends. */
   run->ok = render_server_main(2, argv, &ctx_args);
   atomic_store(&run->done, true);
   return NULL;
}

bool ps5wl_render_server_run(int socket_fd)
{
   pthread_once(&log_once, log_init_once);

   struct run run = {.socket_fd = socket_fd};
   pthread_t thread;

   /* The stock server parses its argv with getopt_long (process-global state) as the first thing render_server_main does. Servers
    * start one at a time: the start lock is held from the reset until getopt consumed the one option (optind reaches 2) or the
    * server already ended; the server itself runs on a child thread so that this thread can watch for that. */
   pthread_mutex_lock(&start_lock);
#if defined(__FreeBSD__) || defined(__PROSPERO__)
   optreset = 1;
   optind = 1;
#else
   optind = 0;
#endif
   if (pthread_create(&thread, NULL, run_main, &run)) {
      pthread_mutex_unlock(&start_lock);
      close(socket_fd);
      return false;
   }
   while (!atomic_load(&run.done) && __atomic_load_n(&optind, __ATOMIC_RELAXED) < 2)
      usleep(100);
   pthread_mutex_unlock(&start_lock);

   pthread_join(thread, NULL);
   return run.ok;
}
