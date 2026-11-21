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

#endif
