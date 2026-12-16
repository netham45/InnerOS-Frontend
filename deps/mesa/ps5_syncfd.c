/* SPDX-License-Identifier: MIT */
#include "ps5_syncfd.h"

#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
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
   unsigned refs; /* worker, plus owner until the pending submission is known */
   bool pending, cancelled, warned;
   uint64_t started_ns;
};
struct ps5wl_ps5_syncfd_ticket {
   struct exported_sync *item;
};

static once_flag export_once = ONCE_FLAG_INIT;
static mtx_t export_lock;
static cnd_t export_changed;
static struct exported_sync *exports;
static int export_initialized;
static int worker_started;
static thrd_t export_thread;
static int export_stop;

/* Diagnostics (RV1): exports made and pending exports whose submission took over 2 s. */
static uint64_t exports_created, exports_late;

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

static uint64_t
monotonic_ns(void)
{
   struct timespec now;
   clock_gettime(CLOCK_MONOTONIC, &now);
   return (uint64_t)now.tv_sec * 1000000000u + now.tv_nsec;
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
         if (!dead && item->cancelled)
            dead = 1;
         if (!dead && item->pending) {
            uint64_t now = monotonic_ns();
            if (!item->warned && now - item->started_ns >= 2000000000ull) {
               fprintf(stderr, "radv/ps5 syncfd pending-export >2s ticket=%p"
                               " submit-not-received t_ns=%llu\n",
                       (void *)item, (unsigned long long)now);
               item->warned = true;
               __atomic_fetch_add(&exports_late, 1, __ATOMIC_RELAXED);
            }
         } else if (!dead && item->source_fd >= 0) {
            struct pollfd source = {.fd = item->source_fd, .events = POLLIN};
            ready = poll(&source, 1, 0) > 0 && (source.revents & POLLIN);
         } else if (!dead) {
            ready = !item->sequence ||
                    item->completed(item->opaque) >= item->sequence;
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
            if (--item->refs == 0)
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
               void *opaque, int source_fd, int *fd,
               struct ps5wl_ps5_syncfd_ticket **ticket)
{
   if (!fd || (source_fd < 0 && !completed) ||
       (source_fd < 0 && !sequence && !ticket))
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
   struct ps5wl_ps5_syncfd_ticket *hold = NULL;
   if (ticket) {
      hold = malloc(sizeof(*hold));
      if (!hold) {
         free(item);
         close(pair[0]);
         close(pair[1]);
         return -ENOMEM;
      }
      hold->item = item;
   }
   *item = (struct exported_sync){.sequence = sequence, .completed = completed,
                                  .opaque = opaque, .writer = pair[1],
                                  .source_fd = source_fd, .refs = ticket ? 2 : 1,
                                  .pending = ticket != NULL,
                                  .started_ns = monotonic_ns()};

   mtx_lock(&export_lock);
   if (!worker_started) {
      if (thrd_create(&export_thread, export_worker, NULL) != thrd_success) {
         mtx_unlock(&export_lock);
         free(item);
         free(hold);
         close(pair[0]);
         close(pair[1]);
         return -ENOMEM;
      }
      worker_started = 1;
   }
   item->next = exports;
   exports = item;
   __atomic_fetch_add(&exports_created, 1, __ATOMIC_RELAXED);
   cnd_signal(&export_changed);
   mtx_unlock(&export_lock);
   *fd = pair[0];
   if (ticket) *ticket = hold;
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
      if (--item->refs == 0)
         free(item);
   }
   cnd_destroy(&export_changed);
   mtx_destroy(&export_lock);
}

int
ps5wl_ps5_syncfd_export(uint64_t sequence, uint64_t (*completed)(void *opaque),
                         void *opaque, int *fd)
{
   return export_payload(sequence, completed, opaque, -1, fd, NULL);
}

int
ps5wl_ps5_syncfd_forward(int source_fd, int *fd)
{
   if (source_fd < 0)
      return -EINVAL;
   int held = dup(source_fd);
   if (held < 0)
      return -errno;
   int rc = export_payload(0, NULL, NULL, held, fd, NULL);
   if (rc)
      close(held);
   return rc;
}

int
ps5wl_ps5_syncfd_export_pending(uint64_t (*completed)(void *opaque),
                                void *opaque, int *fd,
                                struct ps5wl_ps5_syncfd_ticket **ticket)
{
   if (!ticket) return -EINVAL;
   *ticket = NULL;
   return export_payload(0, completed, opaque, -1, fd, ticket);
}

static void
ticket_release(struct ps5wl_ps5_syncfd_ticket *ticket, bool cancel,
               uint64_t sequence, int imported_fd)
{
   if (!ticket) return;
   struct exported_sync *item = ticket->item;
   int held = imported_fd >= 0 ? dup(imported_fd) : -1;
   mtx_lock(&export_lock);
   item->cancelled = cancel || (imported_fd >= 0 && held < 0);
   item->source_fd = held;
   item->sequence = sequence;
   item->pending = false;
   cnd_signal(&export_changed);
   if (--item->refs == 0) free(item);
   mtx_unlock(&export_lock);
   free(ticket);
}

void
ps5wl_ps5_syncfd_ticket_signal(struct ps5wl_ps5_syncfd_ticket *ticket,
                                uint64_t sequence, int imported_fd)
{
   ticket_release(ticket, false, sequence, imported_fd);
}

void
ps5wl_ps5_syncfd_ticket_cancel(struct ps5wl_ps5_syncfd_ticket *ticket)
{
   ticket_release(ticket, true, 0, -1);
}

/* The exports alive now: out = {live, oldest age in ms, created, late}. The list lock is only tried, since the worker holds it while it
 * polls: when it is busy the live count and age of the last successful call stand (returns 1), the counters are always current. */
int
ps5wl_ps5_syncfd_state(uint64_t out[4])
{
   static uint64_t last_live, last_oldest_ms;
   int stale = 1;
   if (export_initialized && mtx_trylock(&export_lock) == thrd_success) {
      const uint64_t now = monotonic_ns();
      uint64_t live = 0, oldest = 0;
      for (const struct exported_sync *item = exports; item; item = item->next) {
         live++;
         if (now > item->started_ns && now - item->started_ns > oldest)
            oldest = now - item->started_ns;
      }
      mtx_unlock(&export_lock);
      last_live = live;
      last_oldest_ms = oldest / 1000000;
      stale = 0;
   }
   out[0] = last_live;
   out[1] = last_oldest_ms;
   out[2] = __atomic_load_n(&exports_created, __ATOMIC_RELAXED);
   out[3] = __atomic_load_n(&exports_late, __ATOMIC_RELAXED);
   return stale;
}
