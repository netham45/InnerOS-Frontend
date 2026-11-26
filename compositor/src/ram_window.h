/* GPU-readable windows over guest RAM: the host half of lkl_gpu_host_ops.scanout_image kind RAM (a 2D resource's backing runs shown without a copy).
 *
 * The runs are pieces of guest RAM (struct lkl_gpu_run: ptr in the core's address space, offset = ptr - guest RAM base); the window shows them back to back at one 16 KiB-aligned address of THIS process that
 * the GPU may read.  PS5: the guest RAM is direct memory this process allocated and donated; Sony's GPU grant (sceKernelMprotect CPU+GPU, what RADV's host-pointer import does) refuses raw page mappings of
 * it (the core's own RAM mapping has no vm object; docs g41), so the window is made of ordinary SDK views of the SAME physical pages (sceKernelMapDirectMemory with CPU+GPU protection at a reserved range),
 * exactly the form RADV's own allocations take.  Elsewhere (the Linux host build) a single 16 KiB-aligned run is already addressable and GPU-importable: it is its own window; several runs cannot be
 * stitched without a copy and are refused.  Never a copy. */
#ifndef PS5WL_RAM_WINDOW_H
#define PS5WL_RAM_WINDOW_H

#include <stddef.h>
#include <stdint.h>

#include "lkl_gpu_host_ops.h"

struct ps5wl_donation;

/* PS5 only (before BOOT): the donated extents the offsets of the runs index (concatenated in donation order). 0 or -errno. */
int ps5wl_ram_window_begin(const struct ps5wl_donation *donation);
/* A window over `runs`.  *window is 16 KiB aligned, *bytes whole 16 KiB groups; *token goes back to ps5wl_ram_window_unmap (NULL: nothing to unmap).  0 or -errno (-ENOTSUP: cannot be shown without a copy). */
int ps5wl_ram_window_map(const struct lkl_gpu_run *runs, unsigned nruns, void **window, size_t *bytes, void **token);
void ps5wl_ram_window_unmap(void *token);

#endif
