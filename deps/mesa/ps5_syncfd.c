/* SPDX-License-Identifier: MIT */
#include "ps5_syncfd.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <threads.h>
#include <time.h>
#include <unistd.h>

struct exported_sync {
   struct exported_sync *next;
   uint64_t sequence;
   uint64_t (*completed)(void *opaque);
   void *opaque;
   int source_fd; /* -1: native queue marker; >=0: imported pollable payload */
   int writer;
};

static once_flag export_once = ONCE_FLAG_INIT;
static mtx_t export_lock;
static cnd_t export_changed;
static struct exported_sync *exports;
static int export_initialized;
static int worker_started;
static thrd_t export_thread;
static int export_stop;

static void
init_exports(void)
{
   if (mtx_init(&export_lock, mtx_plain) != thrd_success)
      return;
   if (cnd_init(&export_changed) != thrd_success) {
      mtx_destroy(&export_lock);
      return;
   }
   export_initialized = 1;
}

static int
export_worker(void *unused)
{
   (void)unused;
   mtx_lock(&export_lock);
   while (!export_stop) {
      while (!exports && !export_stop)
         cnd_wait(&export_changed, &export_lock);
      if (export_stop)
         break;
      struct exported_sync **link = &exports;
      while (*link) {
         struct exported_sync *item = *link;
         struct pollfd peer = {.fd = item->writer, .events = POLLHUP};
         int dead = poll(&peer, 1, 0) > 0 &&
                    (peer.revents & (POLLHUP | POLLERR | POLLNVAL));
         int ready = 0;
         if (!dead && item->source_fd >= 0) {
            struct pollfd source = {.fd = item->source_fd, .events = POLLIN};
            ready = poll(&source, 1, 0) > 0 && (source.revents & POLLIN);
         } else if (!dead) {
            ready = item->completed(item->opaque) >= item->sequence;
         }
         if (ready) {
            /* A disconnected reader is not a fatal SIGPIPE.  The byte becomes
             * readable exactly after the snapshotted operation completes. */
            const char signal = 1;
            (void)send(item->writer, &signal, 1, MSG_NOSIGNAL);
            dead = 1;
         }
         if (dead) {
            *link = item->next;
            if (item->source_fd >= 0)
               close(item->source_fd);
            close(item->writer);
            free(item);
         } else {
            link = &item->next;
         }
      }
      if (exports) {
         struct timespec wake;
         clock_gettime(CLOCK_REALTIME, &wake);
         wake.tv_nsec += 1000000; /* sleep 1 ms; never spin on the GPU */
         if (wake.tv_nsec >= 1000000000) {
            wake.tv_sec++;
            wake.tv_nsec -= 1000000000;
         }
         cnd_timedwait(&export_changed, &export_lock, &wake);
      }
   }
   mtx_unlock(&export_lock);
   return 0;
}

static int
export_payload(uint64_t sequence, uint64_t (*completed)(void *opaque),
               void *opaque, int source_fd, int *fd)
{
   if (!fd || (source_fd < 0 && (!sequence || !completed)))
      return -EINVAL;
   call_once(&export_once, init_exports);
   if (!export_initialized)
      return -ENOMEM;

   int pair[2];
   if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) < 0)
      return -errno;
   struct exported_sync *item = malloc(sizeof(*item));
   if (!item) {
      close(pair[0]);
      close(pair[1]);
      return -ENOMEM;
   }
   *item = (struct exported_sync){.sequence = sequence, .completed = completed,
                                  .opaque = opaque, .writer = pair[1],
                                  .source_fd = source_fd};

   mtx_lock(&export_lock);
   if (!worker_started) {
      if (thrd_create(&export_thread, export_worker, NULL) != thrd_success) {
         mtx_unlock(&export_lock);
         free(item);
         close(pair[0]);
         close(pair[1]);
         return -ENOMEM;
      }
      worker_started = 1;
   }
   item->next = exports;
   exports = item;
   cnd_signal(&export_changed);
   mtx_unlock(&export_lock);
   *fd = pair[0];
   return 0;
}

/* The compositor can unload the RADV DSO while its process stays alive.
 * Never leave a worker executing code from an unmapped library. */
__attribute__((destructor)) static void
finish_exports(void)
{
   if (!export_initialized)
      return;
   mtx_lock(&export_lock);
   export_stop = 1;
   cnd_broadcast(&export_changed);
   mtx_unlock(&export_lock);
   if (worker_started)
      thrd_join(export_thread, NULL);
   while (exports) {
      struct exported_sync *item = exports;
      exports = item->next;
      if (item->source_fd >= 0)
         close(item->source_fd);
      close(item->writer);
      free(item);
   }
   cnd_destroy(&export_changed);
   mtx_destroy(&export_lock);
}

int
ps5wl_ps5_syncfd_export(uint64_t sequence, uint64_t (*completed)(void *opaque),
                         void *opaque, int *fd)
{
   return export_payload(sequence, completed, opaque, -1, fd);
}

int
ps5wl_ps5_syncfd_forward(int source_fd, int *fd)
{
   if (source_fd < 0)
      return -EINVAL;
   int held = dup(source_fd);
   if (held < 0)
      return -errno;
   int rc = export_payload(0, NULL, NULL, held, fd);
   if (rc)
      close(held);
   return rc;
}
