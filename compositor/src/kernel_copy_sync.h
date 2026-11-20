#ifndef PS5WL_KERNEL_COPY_SYNC_H
#define PS5WL_KERNEL_COPY_SYNC_H

/* Call after the SDK CRT has initialized imports, before ps5wl starts threads. */
void ps5wl_kernel_copy_sync_enable(void);

#endif
