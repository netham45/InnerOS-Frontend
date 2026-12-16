/* SPDX-License-Identifier: MIT */
#include "../ps5_syncfd.h"
#include <assert.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

static atomic_uint_fast64_t completed_seq;
static uint64_t completed(void *opaque) {
   assert(opaque == &completed_seq);
   return atomic_load_explicit(&completed_seq, memory_order_acquire);
}
static int readable(int fd, int millis) {
   struct pollfd p = {.fd = fd, .events = POLLIN};
   int rc = poll(&p, 1, millis);
   return rc == 1 && (p.revents & POLLIN);
}
int main(void) {
   int first = -1, second = -1, abandoned = -1;
   assert(ps5wl_ps5_syncfd_export(3, completed, &completed_seq, &first) == 0);
   assert(ps5wl_ps5_syncfd_export(5, completed, &completed_seq, &second) == 0);
   assert(ps5wl_ps5_syncfd_export(100, completed, &completed_seq, &abandoned) == 0);
   close(abandoned); /* Venus vkr closes unused fd without reading it. */
   assert(!readable(first, 20) && !readable(second, 20));
   uint64_t live_state[4];
   const int live_stale = ps5wl_ps5_syncfd_state(live_state);
   assert(live_state[2] == 3 && (live_stale || (live_state[0] == 2 && live_state[1] < 5000)));
   atomic_store_explicit(&completed_seq, 3, memory_order_release);
   assert(readable(first, 300) && !readable(second, 20));
   char byte = 0;
   int chained = -1;
   assert(ps5wl_ps5_syncfd_forward(second, &chained) == 0);
   assert(!readable(chained, 20));
   assert(read(first, &byte, 1) == 1 && byte == 1);
   int feed[2], forwarded = -1;
   assert(pipe(feed) == 0);
   assert(ps5wl_ps5_syncfd_forward(feed[0], &forwarded) == 0);
   close(feed[0]); /* export keeps its own snapshot of the imported fd */
   assert(!readable(forwarded, 20));
   assert(write(feed[1], &byte, 1) == 1);
   assert(readable(forwarded, 300));
   close(feed[1]);
   close(forwarded);
   atomic_store_explicit(&completed_seq, 5, memory_order_release);
   assert(readable(second, 300));
   assert(readable(chained, 300));
   assert(read(chained, &byte, 1) == 1 && byte == 1);
   close(chained);
   close(first);
   close(second);
   /* Export-before-submit must return immediately with an unreadable fd.
    * A Vulkan binary export resets the semaphore's state; the ticket must
    * nonetheless survive until the later queue submission owns its marker. */
   struct ps5wl_ps5_syncfd_ticket *pending = NULL, *cancelled = NULL;
   int delayed = -1, dropped = -1, killed = -1;
   assert(ps5wl_ps5_syncfd_export_pending(completed, &completed_seq,
                                          &delayed, &pending) == 0);
   assert(pending && !readable(delayed, 20));
   ps5wl_ps5_syncfd_ticket_signal(pending, 7, -1);
   assert(!readable(delayed, 20));
   atomic_store_explicit(&completed_seq, 7, memory_order_release);
   assert(readable(delayed, 300));
   assert(read(delayed, &byte, 1) == 1 && byte == 1);
   close(delayed);
   assert(ps5wl_ps5_syncfd_export_pending(completed, &completed_seq,
                                          &dropped, &pending) == 0);
   close(dropped); /* worker may drop its ref before the submitter's ref */
   poll(NULL, 0, 30);
   ps5wl_ps5_syncfd_ticket_signal(pending, 9, -1);
   assert(ps5wl_ps5_syncfd_export_pending(completed, &completed_seq,
                                          &killed, &cancelled) == 0);
   ps5wl_ps5_syncfd_ticket_cancel(cancelled);
   struct pollfd cancelled_poll = {.fd = killed, .events = POLLIN};
   assert(poll(&cancelled_poll, 1, 300) == 1);
   assert(cancelled_poll.revents & POLLHUP);
   close(killed);
   int imported[2], imported_export = -1;
   assert(pipe(imported) == 0);
   assert(ps5wl_ps5_syncfd_export_pending(completed, &completed_seq,
                                          &imported_export, &pending) == 0);
   ps5wl_ps5_syncfd_ticket_signal(pending, 0, imported[0]);
   close(imported[0]);
   assert(!readable(imported_export, 20));
   assert(write(imported[1], &byte, 1) == 1);
   assert(readable(imported_export, 300));
   close(imported[1]);
   close(imported_export);
   poll(NULL, 0, 50); /* the worker drops the closed readers */
   uint64_t state[4];
   int stale = ps5wl_ps5_syncfd_state(state);
   assert(state[2] == 9 && state[3] == 0 && (stale || state[0] == 0));
   puts("ps5_syncfd: completion snapshots, deferred submit, imported payload, and closed-reader cleanup passed");
   return 0;
}
