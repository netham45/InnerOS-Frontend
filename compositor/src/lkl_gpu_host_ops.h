/* The host side of the core's virtio-gpu device (BOOT argument lkl_ctl_boot_args.gpu_ops). gpu_host.c implements it.
 * Everything from the "the GPU host" banner to the layout assert below is copied byte for byte from the core's ABI header
 * (core/include/lkl_core_abi.h of the lkl-kernel tree); stage-core-abi.py --verify-gpu-ops compares the two.
 * When the sealed lkl_core_abi.h is on the include path (the session build) it is the one definition and this file only includes it. */
#ifndef LKL_GPU_HOST_OPS_H
#define LKL_GPU_HOST_OPS_H

#include <stdint.h>

#if defined(__has_include) && __has_include("lkl_core_abi.h")
#include "lkl_core_abi.h"
#else
/* ---- the GPU host: stock virglrenderer embedded in the process that BOOTs the core ---------------------------------------------------------------------------------------
 * The virtio-gpu device (core/dev/dev_gpu*.c) is a pure device model over this table; the compositor fills it with calls into UNPATCHED virglrenderer (vrend for guest virgl, vkr through the stock
 * render server for guest Venus).  Core and compositor are one process: every pointer below (command buffers, iovecs) is a plain pointer into guest RAM the core donated, nothing is copied.
 * The types behind the struct tags are the virglrenderer.h ones; the core never includes that header, it mirrors the field layout of the three structs it fills (static-asserted in core/dev/dev_gpu.h).
 * The scalar types are the LP64 uint32_t / uint64_t (unsigned int / unsigned long) so that this header can be copied verbatim into a compiler that includes <stdint.h>.
 *
 * Threading: every virgl_* entry (ctx_*, submit_cmd, resource_*, attach/detach_iov, transfer_*, create_blob, context_create_fence, get_cap_set, fill_caps) and scanout_image / image_release are called from ONE core thread (the GL thread).
 * venus_connect() is called from a Venus context thread of the core; the fd it returns belongs to the descriptor table of the calling thread and the core closes it.  fence_cb may be called from any thread.
 * Return values are the stock ones (0 = success, otherwise a negative errno or any nonzero value) except where stated.
 *
 * Venus: venus_connect() returns a new SOCK_SEQPACKET descriptor served by a fresh stock render_server_main thread; the core speaks stock server/render_protocol.h on it (client ops INIT, CREATE_CONTEXT,
 * DESTROY_CONTEXT; context ops INIT, CREATE_RESOURCE, IMPORT_RESOURCE, DESTROY_RESOURCE, SUBMIT_CMD, SUBMIT_FENCE).  The context INIT carries a 16 KiB SHM of u32 timelines and, as its second descriptor, the
 * write end of a non-blocking descriptor pair the stock render_context writes 8 bytes to whenever a timeline moves (the wake); the core waits for it in kqueue and then reads the timelines.
 * shutdown() destroys everything the host still holds, cleans virglrenderer up and joins the render-server threads; the core calls it last, after every context was destroyed.
 */
#define LKL_GPU_HOST_OPS_VERSION 2
/* ---- scanout images: the guest's pixels shown where they are, no copy ---------------------------------------------------------------------------------------------------------
 * scanout_image() turns the memory that holds a scanout's pixels into an IMAGE the display can sample in place; the core forwards the image's descriptor to the compositor unchanged and never reads a
 * pixel on this route (no transfer_read_iov, no row copy).  The host builds the descriptor (it knows the GPU, the core does not): LKL_GPU_IMAGE_WORDS u32 words,
 *   [0,1] address of the window the compositor samples (16 KiB aligned, mapped in THIS process with the GPU granted)   [2,3] bytes of the window (multiple of 16 KiB)   [4] alignment (0x4000)
 *   [5] width  [6] height  [7..10] depth, mips, layers, samples (1)  [11] VkFormat  [12] VkImageUsageFlags  [13] VkImageCreateFlags  [14] VkImageTiling  [15,16] DRM format modifier
 *   [17] planes (1)  [18] plane 0 row pitch in bytes  [19] plane 0 byte offset  [20,21] 0  [22] image flags: 1 = the driver's native layout of a 3D image, 2 = a linear window over pixels the core
 *   or a blob holds, 4 = rows are bottom-up (the resource has no Y_0_TOP: the compositor flips when it samples).
 * The image stays valid until image_release(handle) (called exactly once per successful scanout_image, before the memory behind it goes: before RESOURCE_UNREF / DETACH_BACKING completes, at HALT).
 * kind:  TEXTURE  res_id names a host-created 3D resource (virgl texture): the host exports its own image;   BLOB  res_id names a host-created virgl blob: a linear window over its host mapping;
 *        RAM  `runs` are the pieces of a 2D resource's guest backing in order (ptr = address in guest RAM, offset = ptr - guest RAM base; every offset 16 KiB aligned, every length but the last a multiple of
 *        16 KiB): the host maps the SAME pages back to back in one window it may hand to the GPU (a plain guest pointer need not be GPU-grantable, e.g. the console's GPU grant refuses raw page mappings);
 *        FD  fd is a shared-memory object the core holds (a Venus blob, `size` bytes): the host maps it for the GPU, the core keeps the descriptor open until image_release.
 * width/height/stride/offset/format describe the framebuffer (plane 0, row 0 at `offset`; format = the virtio-gpu format, only B8G8R8A8 / B8G8R8X8 / R8G8B8A8 / R8G8B8X8 can be shown without a swizzle).
 * Returns 0, or a negative errno (-ENOTSUP: the host cannot show this memory without a copy: the core fails the guest's SET_SCANOUT, it never falls back to a readback). */
#define LKL_GPU_IMAGE_WORDS 23
#define LKL_GPU_SRC_TEXTURE 1u
#define LKL_GPU_SRC_BLOB    2u
#define LKL_GPU_SRC_RAM     3u
#define LKL_GPU_SRC_FD      4u
#define LKL_GPU_SRC_F_Y0_TOP 1u         /* TEXTURE: the resource was created with VIRGL_RESOURCE_Y_0_TOP (its rows are stored bottom-up) */
struct lkl_gpu_run { void *ptr; unsigned long offset, length; };
struct lkl_gpu_scanout_src {
    unsigned int kind, res_id, width, height, stride, offset, format, flags;
    const struct lkl_gpu_run *runs;     /* RAM */
    unsigned int nruns;
    int fd;                             /* FD */
    unsigned long size;                 /* RAM: bytes of the runs in total; FD: bytes of the object */
};
struct lkl_gpu_image { unsigned long handle; unsigned int desc[LKL_GPU_IMAGE_WORDS]; unsigned int reserved; };   /* handle: nonzero, opaque to the core */
_Static_assert(sizeof(struct lkl_gpu_scanout_src) == 56 && sizeof(struct lkl_gpu_image) == 8 + 24 * 4, "gpu scanout image layout");
struct virgl_renderer_resource_create_args;
struct virgl_renderer_resource_create_blob_args;
struct virgl_box;
struct iovec;
struct lkl_gpu_host_ops {
    unsigned int version, size;                                   /* LKL_GPU_HOST_OPS_VERSION, sizeof(struct lkl_gpu_host_ops) */
    /* capsets: VIRGL2 (id 2) and VENUS (id 4) via stock virgl_renderer_get_cap_set / virgl_renderer_fill_caps; get_cap_set returns 0 and fills *max_size nonzero for a capset the host serves */
    int  (*get_cap_set)(unsigned int set, unsigned int *max_ver, unsigned int *max_size);
    void (*fill_caps)(unsigned int set, unsigned int ver, void *caps);
    /* virgl (vrend): 1:1 the stock virgl_renderer_* functions */
    int  (*ctx_create)(unsigned int ctx_id, unsigned int ctx_flags, unsigned int nlen, const char *name);
    void (*ctx_destroy)(unsigned int ctx_id);
    int  (*submit_cmd)(void *buf, int ctx_id, int ndw);
    int  (*resource_create)(struct virgl_renderer_resource_create_args *a, struct iovec *iov, unsigned int niov);
    void (*resource_unref)(unsigned int res_id);
    int  (*attach_iov)(unsigned int res_id, struct iovec *iov, int niov);
    void (*detach_iov)(unsigned int res_id);
    void (*ctx_attach_resource)(int ctx_id, int res_id);
    void (*ctx_detach_resource)(int ctx_id, int res_id);
    int  (*transfer_write_iov)(unsigned int handle, unsigned int ctx_id, int level, unsigned int stride, unsigned int layer_stride, struct virgl_box *box, unsigned long offset, struct iovec *iov, unsigned int niov);
    int  (*transfer_read_iov)(unsigned int handle, unsigned int ctx_id, unsigned int level, unsigned int stride, unsigned int layer_stride, struct virgl_box *box, unsigned long offset, struct iovec *iov, int niov);
    int  (*create_blob)(const struct virgl_renderer_resource_create_blob_args *a);
    int  (*resource_map)(unsigned int res_id, void **map, unsigned long *size);
    int  (*resource_unmap)(unsigned int res_id);
    int  (*context_create_fence)(unsigned int ctx_id, unsigned int flags, unsigned int ring_idx, unsigned long fence_id);
    /* Venus: a new SOCK_SEQPACKET descriptor (>= 0) served by a fresh stock render_server_main thread, or a negative errno */
    int  (*venus_connect)(void);
    /* set by the core before the first virgl call: the vrend sync-thread fence completion (the stock write_context_fence callback) */
    void (*set_fence_cb)(void (*cb)(void *cookie, unsigned int ctx_id, unsigned int ring_idx, unsigned long fence_id), void *cookie);
    /* scanout images (see above): a zero-copy image of the memory behind a scanout, and its release */
    int  (*scanout_image)(const struct lkl_gpu_scanout_src *src, struct lkl_gpu_image *out);
    void (*image_release)(unsigned long handle);
    /* HALT: destroy all, clean up, join the render-server threads */
    void (*shutdown)(void);
};
_Static_assert(sizeof(unsigned int) == 4 && sizeof(unsigned long) == 8, "gpu host ops: LP64 scalar types");
_Static_assert(sizeof(struct lkl_gpu_host_ops) == 8 + 22 * 8, "gpu host ops layout");
#endif

#endif
