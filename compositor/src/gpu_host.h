/* The compositor's GPU host: stock virglrenderer 1.2.0 (vrend for guest virgl GL, vkr through stock render-server threads for guest
 * Venus) driven directly by the core's virtio-gpu device model through struct lkl_gpu_host_ops (lkl_gpu_host_ops.h). PS5 session builds. */
#ifndef PS5WL_GPU_HOST_H
#define PS5WL_GPU_HOST_H

struct lkl_gpu_host_ops;

/* The ops table handed to the core at BOOT. virglrenderer starts inside the first op that needs it, on the core's GL thread (vrend binds
 * its GL context to the thread that initialises it), and again after a HALT stopped it. */
const struct lkl_gpu_host_ops *ps5wl_gpu_host_ops(void);

/* Idempotent: what ops->shutdown does (destroy every context and resource, clean virglrenderer up, join every render-server thread). */
void ps5wl_gpu_host_stop(void);

#endif
