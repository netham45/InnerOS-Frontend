/* SPDX-License-Identifier: MIT */
#ifndef PS5WL_PS5_SYNCFD_H
#define PS5WL_PS5_SYNCFD_H

#include <stdint.h>

/* A snapshot of one submitted GPU completion marker.  The fd is readable
 * only after completed(opaque) reaches sequence; the caller owns the fd.
 * Returns 0 or a negative errno.  One sleeping worker serves all exports. */
int ps5wl_ps5_syncfd_export(uint64_t sequence, uint64_t (*completed)(void *opaque),
                            void *opaque, int *fd);
/* Forward an imported pollable payload through a fresh fd.  Its read
 * readiness is snapshotted independently of the source's lifetime. */
int ps5wl_ps5_syncfd_forward(int source_fd, int *fd);
/* The binary semaphore has not been submitted yet. Return an unreadable fd
 * immediately and retain an independent ticket: a later signal submission
 * supplies its GPU sequence (or an imported pollable fd). The producer holds
 * one ticket reference until signal or cancellation; the worker holds another
 * until completion or reader close. reset() does not cancel an exported
 * payload, per Vulkan SYNC_FD copy-transference semantics. */
struct ps5wl_ps5_syncfd_ticket;
int ps5wl_ps5_syncfd_export_pending(uint64_t (*completed)(void *opaque),
                                   void *opaque, int *fd,
                                   struct ps5wl_ps5_syncfd_ticket **ticket);
void ps5wl_ps5_syncfd_ticket_signal(struct ps5wl_ps5_syncfd_ticket *ticket,
                                   uint64_t sequence, int imported_fd);
void ps5wl_ps5_syncfd_ticket_cancel(struct ps5wl_ps5_syncfd_ticket *ticket);
/* Diagnostics: out = {exports alive, age of the oldest in ms, exports made, pending exports that waited over 2 s for their submission}.
 * Never blocks on the export lock; returns 1 when the first two are from an earlier call because the lock was busy. */
int ps5wl_ps5_syncfd_state(uint64_t out[4]);

#endif
