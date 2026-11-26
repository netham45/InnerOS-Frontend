/* The GPU host of the guest's virtio-gpu: stock virglrenderer (vrend + the stock render server) behind struct lkl_gpu_host_ops.
 *
 * - virgl (vrend): initialised with USE_EGL | USE_SURFACELESS | THREAD_SYNC | ASYNC_FENCE_CB | RENDER_SERVER, callbacks version 3. vrend
 *   binds its GL context to the calling thread; the core calls every op that reaches vrend (and get_cap_set / fill_caps, which fill
 *   VIRGL2's caps from GL) from one thread, and the first of those calls initialises the library on that thread.
 * - Venus (vkr): the stock render server (server/render_server.c, unmodified) runs on a thread of this process per connection. The
 *   connection virglrenderer's own proxy uses comes from the get_server_fd callback; venus_connect() hands the core another one, over
 *   which the core speaks the stock render protocol (render_protocol.h).
 * - HALT: ops->shutdown destroys every context and resource, cleans virglrenderer up and joins every render-server thread.
 * - Scanout images (scanout_image / image_release): the memory behind the guest's scanout as a window of this process the GPU can read, never a copy and never a readback: a 2D resource's guest pages as
 *   SDK views the GPU may be granted (ram_window.c), a Venus blob's shared-memory object, a vrend blob's host mapping, a vrend texture exported through the stock public API (get_info_ext +
 *   get_fd_for_texture2).  Every image lives in gpu_image.c's table until the core released it AND the compositor (zc_scanout.c) dropped its claim.
 */
#define _GNU_SOURCE
#include "gpu_host.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <virglrenderer.h>

#include "lkl_gpu_host_ops.h"
#include "gpu_image.h"
#include "ps5wl_render_server.h"
#include "ram_window.h"
#include "backend/ps5/zc_desc.h"

#ifdef PS5WL_PS5
#include "ps5log.h"
#define host_log(...) ps5log(__VA_ARGS__)
#else
#include <stdio.h>
#define host_log(...) (fprintf(stderr, "gpu-host: " __VA_ARGS__), fputc('\n', stderr))
#endif

/* A render-server thread and the descriptors that end it. The server owns server_fd and closes it when it ends; hangup is our own
 * duplicate of the CLIENT end: shutdown(2) on a socket acts on the connection, so it ends the server even when the core still holds its
 * descriptor. */
struct server {
	struct server *next;
	pthread_t thread;
	int server_fd;
	int hangup_fd;
};

static pthread_mutex_t host_lock = PTHREAD_MUTEX_INITIALIZER;       /* init / shutdown of virglrenderer */
static atomic_bool host_up;
static pthread_mutex_t servers_lock = PTHREAD_MUTEX_INITIALIZER;
static struct server *servers;

static pthread_mutex_t sink_lock = PTHREAD_MUTEX_INITIALIZER;
static void (*sink_cb)(void *cookie, uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id);
static void *sink_cookie;

static int cloexec_pair(int fds[2])
{
	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fds))
		return -errno;
	/* The console's libc ignores SOCK_CLOEXEC: set it with fcntl. */
	for (int i = 0; i < 2; i++)
		(void)fcntl(fds[i], F_SETFD, FD_CLOEXEC);
	return 0;
}

static void *server_main(void *arg)
{
	struct server *server = arg;
	const bool ok = ps5wl_render_server_run(server->server_fd);
	if (!ok)
		host_log("render server ended with an error");
	return NULL;
}

/* A new connection: one socketpair, one render-server thread on the server end. Returns the client end (the caller's) or -errno. */
static int server_start(void)
{
	int fds[2];
	int err = cloexec_pair(fds);
	if (err)
		return err;
	struct server *server = calloc(1, sizeof(*server));
	const int hangup = fcntl(fds[0], F_DUPFD, 3);
	if (!server || hangup < 0) {
		err = server ? -errno : -ENOMEM;
		free(server);
		close(fds[0]);
		close(fds[1]);
		return err;
	}
	(void)fcntl(hangup, F_SETFD, FD_CLOEXEC);
	server->server_fd = fds[1];
	server->hangup_fd = hangup;
	pthread_mutex_lock(&servers_lock);
	err = -pthread_create(&server->thread, NULL, server_main, server);
	if (!err) {
		server->next = servers;
		servers = server;
	}
	pthread_mutex_unlock(&servers_lock);
	if (err) {
		close(hangup);
		close(fds[0]);
		close(fds[1]);
		free(server);
		return err;
	}
	return fds[0];
}

/* Ends every server: hang up its connection, join its thread (which closes the server end and joins its workers). */
static void servers_join(void)
{
	pthread_mutex_lock(&servers_lock);
	struct server *list = servers;
	servers = NULL;
	pthread_mutex_unlock(&servers_lock);
	while (list) {
		struct server *server = list;
		list = server->next;
		shutdown(server->hangup_fd, SHUT_RDWR);
		pthread_join(server->thread, NULL);
		close(server->hangup_fd);
		free(server);
	}
}

static void forward_fence(void *cookie, uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id)
{
	(void)cookie;
	pthread_mutex_lock(&sink_lock);
	void (*cb)(void *, uint32_t, uint32_t, uint64_t) = sink_cb;
	void *sink = sink_cookie;
	pthread_mutex_unlock(&sink_lock);
	if (cb)
		cb(sink, ctx_id, ring_idx, fence_id);
}

/* ctx0 fences (virgl_renderer_create_fence) are not used: the core fences contexts. A completion would be ring 0 of context 0. */
static void write_fence(void *cookie, uint32_t fence)
{
	forward_fence(cookie, 0, 0, fence);
}

static int get_server_fd(void *cookie, uint32_t version)
{
	(void)cookie;
	if (version != 0)
		return -1;
	const int fd = server_start();
	return fd < 0 ? -1 : fd;
}

static struct virgl_renderer_callbacks callbacks = {
	.version = 3,
	.write_fence = write_fence,
	.write_context_fence = forward_fence,
	.get_server_fd = get_server_fd,
};
static int cookie_object;

static void drain_blob_releases(void);

static int host_ensure(void)
{
	if (atomic_load_explicit(&host_up, memory_order_acquire)) {
		drain_blob_releases();
		return 0;
	}
	pthread_mutex_lock(&host_lock);
	int rc = 0;
	if (!atomic_load_explicit(&host_up, memory_order_relaxed)) {
		rc = virgl_renderer_init(&cookie_object,
				VIRGL_RENDERER_USE_EGL | VIRGL_RENDERER_USE_SURFACELESS | VIRGL_RENDERER_THREAD_SYNC |
				VIRGL_RENDERER_ASYNC_FENCE_CB | VIRGL_RENDERER_RENDER_SERVER, &callbacks);
		if (rc) {
			host_log("virgl_renderer_init failed rc=%d", rc);
			virgl_renderer_cleanup(&cookie_object);
			servers_join();
			rc = rc < 0 ? rc : -rc;
		} else {
			atomic_store_explicit(&host_up, true, memory_order_release);
		}
	}
	pthread_mutex_unlock(&host_lock);
	return rc;
}

static bool host_running(void)
{
	return atomic_load_explicit(&host_up, memory_order_acquire);
}

/* vrend's host mapping of a blob (virgl_renderer_resource_map refuses a second map): the core's MAP_BLOB window and a scanout image share one, counted. The unmap is vrend's, so it runs on the
 * GL thread: a reference dropped by the compositor's thread is queued and returned by the next op (or HALT). */
struct blob_map {
	struct blob_map *next;
	uint32_t res;
	void *map;
	uint64_t size;
	unsigned refs;
};
static pthread_mutex_t blob_lock = PTHREAD_MUTEX_INITIALIZER;
static struct blob_map *blob_maps;
static uint32_t deferred_res[256];
static unsigned deferred_n;

static int blob_map_acquire(uint32_t res, void **map, uint64_t *size)
{
	pthread_mutex_lock(&blob_lock);
	struct blob_map *b = blob_maps;
	while (b && b->res != res)
		b = b->next;
	if (!b) {
		void *m = NULL;
		uint64_t sz = 0;
		int rc = virgl_renderer_resource_map(res, &m, &sz);
		if (rc || !m) {
			pthread_mutex_unlock(&blob_lock);
			return rc ? rc : -EINVAL;
		}
		b = calloc(1, sizeof(*b));
		if (!b) {
			(void)virgl_renderer_resource_unmap(res);
			pthread_mutex_unlock(&blob_lock);
			return -ENOMEM;
		}
		b->res = res;
		b->map = m;
		b->size = sz;
		b->next = blob_maps;
		blob_maps = b;
	}
	b->refs++;
	*map = b->map;
	*size = b->size;
	pthread_mutex_unlock(&blob_lock);
	return 0;
}

static int blob_map_release(uint32_t res)
{
	int rc = -EINVAL;
	pthread_mutex_lock(&blob_lock);
	for (struct blob_map **pp = &blob_maps; *pp; pp = &(*pp)->next) {
		struct blob_map *b = *pp;
		if (b->res != res)
			continue;
		if (--b->refs == 0) {
			*pp = b->next;
			free(b);
			rc = virgl_renderer_resource_unmap(res);
		} else {
			rc = 0;
		}
		break;
	}
	pthread_mutex_unlock(&blob_lock);
	return rc;
}

static void defer_blob_release(uint32_t res)
{
	pthread_mutex_lock(&blob_lock);
	if (deferred_n < sizeof(deferred_res) / sizeof(deferred_res[0]))
		deferred_res[deferred_n++] = res;
	else
		host_log("deferred blob release table full: res %u stays mapped", res);
	pthread_mutex_unlock(&blob_lock);
}

static void drain_blob_releases(void)
{
	for (;;) {
		pthread_mutex_lock(&blob_lock);
		if (!deferred_n) {
			pthread_mutex_unlock(&blob_lock);
			return;
		}
		const uint32_t res = deferred_res[--deferred_n];
		pthread_mutex_unlock(&blob_lock);
		(void)blob_map_release(res);
	}
}

/* ---- the ops ---- */

static int op_get_cap_set(uint32_t set, uint32_t *max_ver, uint32_t *max_size)
{
	int rc = host_ensure();
	if (rc)
		return rc;
	*max_ver = 0;
	*max_size = 0;
	virgl_renderer_get_cap_set(set, max_ver, max_size);
	return *max_size ? 0 : -EINVAL;
}

static void op_fill_caps(uint32_t set, uint32_t ver, void *caps)
{
	if (host_ensure() == 0)
		virgl_renderer_fill_caps(set, ver, caps);
}

static int op_ctx_create(uint32_t ctx_id, uint32_t ctx_flags, uint32_t nlen, const char *name)
{
	int rc = host_ensure();
	return rc ? rc : virgl_renderer_context_create_with_flags(ctx_id, ctx_flags, nlen, name);
}

static void op_ctx_destroy(uint32_t ctx_id)
{
	if (host_running())
		virgl_renderer_context_destroy(ctx_id);
}

static int op_submit_cmd(void *buf, int ctx_id, int ndw)
{
	int rc = host_ensure();
	return rc ? rc : virgl_renderer_submit_cmd(buf, ctx_id, ndw);
}

static int op_resource_create(struct virgl_renderer_resource_create_args *args, struct iovec *iov, uint32_t niov)
{
	int rc = host_ensure();
	return rc ? rc : virgl_renderer_resource_create(args, iov, niov);
}

static void op_resource_unref(uint32_t res_id)
{
	if (host_running())
		virgl_renderer_resource_unref(res_id);
}

static int op_attach_iov(uint32_t res_id, struct iovec *iov, int niov)
{
	int rc = host_ensure();
	return rc ? rc : virgl_renderer_resource_attach_iov((int)res_id, iov, niov);
}

static void op_detach_iov(uint32_t res_id)
{
	if (host_running())
		virgl_renderer_resource_detach_iov((int)res_id, NULL, NULL);
}

static void op_ctx_attach_resource(int ctx_id, int res_id)
{
	if (host_running())
		virgl_renderer_ctx_attach_resource(ctx_id, res_id);
}

static void op_ctx_detach_resource(int ctx_id, int res_id)
{
	if (host_running())
		virgl_renderer_ctx_detach_resource(ctx_id, res_id);
}

static int op_transfer_write_iov(uint32_t handle, uint32_t ctx_id, int level, uint32_t stride, uint32_t layer_stride,
		struct virgl_box *box, uint64_t offset, struct iovec *iov, unsigned niov)
{
	int rc = host_ensure();
	return rc ? rc : virgl_renderer_transfer_write_iov(handle, ctx_id, level, stride, layer_stride, box, offset, iov, niov);
}

static int op_transfer_read_iov(uint32_t handle, uint32_t ctx_id, uint32_t level, uint32_t stride, uint32_t layer_stride,
		struct virgl_box *box, uint64_t offset, struct iovec *iov, int niov)
{
	int rc = host_ensure();
	return rc ? rc : virgl_renderer_transfer_read_iov(handle, ctx_id, level, stride, layer_stride, box, offset, iov, niov);
}

static int op_create_blob(const struct virgl_renderer_resource_create_blob_args *args)
{
	int rc = host_ensure();
	return rc ? rc : virgl_renderer_resource_create_blob(args);
}

static int op_resource_map(uint32_t res_id, void **map, uint64_t *size)
{
	int rc = host_ensure();
	return rc ? rc : blob_map_acquire(res_id, map, size);
}

static int op_resource_unmap(uint32_t res_id)
{
	int rc = host_ensure();
	return rc ? rc : blob_map_release(res_id);
}

/* ---- scanout images (struct lkl_gpu_image, lkl_core_abi.h): the memory behind a scanout as a window of this process the GPU can read, never a copy ---- */

#define GROUP 0x4000u
#define IMAGE_IDLE_MS 3000u

/* What backs one image, released when the image's last claim goes (gpu_image.c). */
struct window {
	unsigned kind;
	uint32_t res;
	void *map;              /* an mmap of a shared-memory object (FD, TEXTURE), NULL otherwise */
	size_t map_bytes;
	void *ram_token;        /* RAM: the SDK views */
	bool blob;              /* BLOB: a reference on vrend's host mapping of res */
};

static void window_free(void *priv)
{
	struct window *w = priv;
	if (w->kind == LKL_GPU_SRC_RAM)
		ps5wl_ram_window_unmap(w->ram_token);
	else if (w->map)
		munmap(w->map, w->map_bytes);
	if (w->blob)
		defer_blob_release(w->res);
	free(w);
}

static int vk_format_of(unsigned virtio_format, uint32_t *vk)
{
	switch (virtio_format) {
	case 1: case 2:  *vk = VK_FORMAT_B8G8R8A8_UNORM; return 0;     /* B8G8R8A8 / B8G8R8X8: bytes B, G, R, A|X */
	case 67: case 134: *vk = VK_FORMAT_R8G8B8A8_UNORM; return 0;   /* R8G8B8A8 / R8G8B8X8: bytes R, G, B, A|X */
	default: return -ENOTSUP;                                      /* the other orders need a swizzle */
	}
}

/* A linear window over `bytes` at `base` + offset: the picture starts at row 0 = `offset`; the descriptor names a 16 KiB-aligned address, so the offset must keep it aligned. */
static int linear_desc(uint32_t desc[PS5WL_GPU_IMAGE_WORDS], void *base, uint64_t bytes, const struct lkl_gpu_scanout_src *s, unsigned image_flags)
{
	uint32_t vk;
	int rc = vk_format_of(s->format, &vk);
	if (rc)
		return rc;
	if (!s->width || !s->height || s->stride < s->width * 4u || (s->stride & 3u) || s->offset > bytes)
		return -EINVAL;
	char *window = (char *)base + s->offset;
	const uint64_t avail = bytes - s->offset;
	const uint64_t need = (uint64_t)s->stride * (s->height - 1) + (uint64_t)s->width * 4u;
	if (((uintptr_t)window & (GROUP - 1)) || need > avail)
		return -ENOTSUP;
	ps5_zc_desc_fill(desc, window, avail & ~(uint64_t)(GROUP - 1), s->width, s->height, s->stride, vk, image_flags);
	return 0;
}

/* A shared-memory object mapped for the GPU: the window of FD (the core's Venus blob) and TEXTURE (the stock vrend export). fd stays the caller's. */
static void *map_object(int fd, size_t bytes)
{
	void *m = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	return m == MAP_FAILED ? NULL : m;
}

/* TEXTURE: the image of a vrend 3D resource through the stock public API only: virgl_renderer_resource_get_info_ext tells whether vrend can export it and in which fourcc / modifier,
 * virgl_renderer_get_fd_for_texture2 hands out the memory (on the PS5 an exportable allocation of our RADV is a shared-memory object: deps/mesa/patches/0027). Anything vrend cannot export is refused:
 * the core never reads it back. */
static int texture_image(const struct lkl_gpu_scanout_src *s, struct window *w, uint32_t desc[PS5WL_GPU_IMAGE_WORDS])
{
	struct virgl_renderer_resource_info_ext info;
	memset(&info, 0, sizeof(info));
	if (virgl_renderer_resource_get_info_ext((int)s->res_id, &info))
		return -EINVAL;
	if (!info.has_dmabuf_export || info.planes > 1)
		return -ENOTSUP;
	uint32_t vk;
	switch (info.base.drm_fourcc) {
	case DRM_FORMAT_ABGR8888: case DRM_FORMAT_XBGR8888: vk = VK_FORMAT_R8G8B8A8_UNORM; break;   /* vrend keeps the guest's BGRA as RGBA GL textures */
	case DRM_FORMAT_ARGB8888: case DRM_FORMAT_XRGB8888: vk = VK_FORMAT_B8G8R8A8_UNORM; break;
	default: return -ENOTSUP;
	}
	int fd = -1, stride = 0, offset = 0;
	if (virgl_renderer_get_fd_for_texture2(info.base.tex_id, &fd, &stride, &offset) || fd < 0)
		return -ENOTSUP;
	struct stat st;
	if (fstat(fd, &st) || st.st_size <= 0 || (st.st_size & (GROUP - 1)) || offset < 0 || (uint64_t)offset >= (uint64_t)st.st_size) {
		close(fd);
		return -ENOTSUP;
	}
	void *m = map_object(fd, (size_t)st.st_size);
	close(fd);                                  /* the mapping keeps the object */
	if (!m)
		return -EIO;
	w->map = m;
	w->map_bytes = (size_t)st.st_size;
	char *window = (char *)m + offset;
	if ((uintptr_t)window & (GROUP - 1))
		return -ENOTSUP;
	const unsigned flip = (s->flags & LKL_GPU_SRC_F_Y0_TOP) ? PS5_ZC_IMAGE_Y_FLIP : 0;
	const uint64_t bytes = ((uint64_t)st.st_size - (uint64_t)offset) & ~(uint64_t)(GROUP - 1);
	if (info.modifiers == DRM_FORMAT_MOD_LINEAR) {      /* a linear export: a window with its own row pitch */
		if (stride < (int)(s->width * 4u) || (stride & 3) || (uint64_t)stride * (s->height - 1) + (uint64_t)s->width * 4u > bytes)
			return -ENOTSUP;
		ps5_zc_desc_fill(desc, window, bytes, s->width, s->height, (uint32_t)stride, vk, PS5_ZC_IMAGE_DUMB_WINDOW | flip);
	} else {                                            /* the driver's own layout: the compositor's RADV imports it as an aliasable optimal image */
		ps5_zc_desc_fill(desc, window, bytes, s->width, s->height, 0, vk, PS5_ZC_IMAGE_NATIVE | flip);
	}
	return 0;
}

static int op_scanout_image(const struct lkl_gpu_scanout_src *s, struct lkl_gpu_image *out)
{
	uint32_t desc[PS5WL_GPU_IMAGE_WORDS];
	if (!s || !out)
		return -EINVAL;
	struct window *w = calloc(1, sizeof(*w));
	if (!w)
		return -ENOMEM;
	w->kind = s->kind;
	w->res = s->res_id;
	int rc;
	switch (s->kind) {
	case LKL_GPU_SRC_RAM: {
		void *window = NULL;
		size_t bytes = 0;
		rc = s->runs && s->nruns ? ps5wl_ram_window_map(s->runs, s->nruns, &window, &bytes, &w->ram_token) : -EINVAL;
		if (!rc) {
			rc = linear_desc(desc, window, bytes, s, PS5_ZC_IMAGE_DUMB_WINDOW);
			if (rc)
				ps5wl_ram_window_unmap(w->ram_token);
		}
		break;
	}
	case LKL_GPU_SRC_FD: {
		void *m = s->fd >= 0 && s->size ? map_object(s->fd, (size_t)s->size) : NULL;
		rc = m ? 0 : -EIO;
		if (!rc) {
			w->map = m;
			w->map_bytes = (size_t)s->size;
			rc = linear_desc(desc, m, s->size & ~(uint64_t)(GROUP - 1), s, PS5_ZC_IMAGE_DUMB_WINDOW);
			if (rc) {
				munmap(m, w->map_bytes);
				w->map = NULL;
			}
		}
		break;
	}
	case LKL_GPU_SRC_BLOB: {
		void *m = NULL;
		uint64_t size = 0;
		rc = host_ensure();
		if (!rc)
			rc = blob_map_acquire(s->res_id, &m, &size);
		if (!rc) {
			w->blob = true;
			rc = linear_desc(desc, m, size & ~(uint64_t)(GROUP - 1), s, PS5_ZC_IMAGE_DUMB_WINDOW);
			if (rc) {
				blob_map_release(s->res_id);
				w->blob = false;
			}
		}
		break;
	}
	case LKL_GPU_SRC_TEXTURE:
		rc = host_ensure();
		if (!rc)
			rc = texture_image(s, w, desc);
		if (rc && w->map) {
			munmap(w->map, w->map_bytes);
			w->map = NULL;
		}
		break;
	default:
		rc = -EINVAL;
	}
	if (rc) {
		free(w);
		return rc < 0 ? rc : -rc;
	}
	memset(out, 0, sizeof(*out));
	memcpy(out->desc, desc, sizeof(desc));
	out->handle = ps5wl_gpu_image_add(desc, window_free, w);
	if (!out->handle) {
		window_free(w);
		return -ENOMEM;
	}
	return 0;
}

static void op_image_release(unsigned long handle)
{
	if (ps5wl_gpu_image_release(handle))
		host_log("image_release: handle %lu is not a live image", handle);
}

static int op_context_create_fence(uint32_t ctx_id, uint32_t flags, uint32_t ring_idx, uint64_t fence_id)
{
	int rc = host_ensure();
	return rc ? rc : virgl_renderer_context_create_fence(ctx_id, flags, ring_idx, fence_id);
}

static int op_venus_connect(void)
{
	return server_start();
}

static void op_set_fence_cb(void (*cb)(void *, uint32_t, uint32_t, uint64_t), void *cookie)
{
	pthread_mutex_lock(&sink_lock);
	sink_cb = cb;
	sink_cookie = cookie;
	pthread_mutex_unlock(&sink_lock);
}

void ps5wl_gpu_host_stop(void)
{
	/* The core released every image before it calls shutdown; the compositor drops its own claims when the core's connection goes. A window it still holds stays mapped: the
	 * memory behind it must not be returned while it is. Blob mappings come back to vrend on this (the GL) thread before vrend goes. */
	const unsigned held = ps5wl_gpu_image_wait_idle(IMAGE_IDLE_MS);
	if (held)
		host_log("shutdown: %u scanout images are still held by the compositor; their windows stay mapped", held);
	drain_blob_releases();
	pthread_mutex_lock(&host_lock);
	if (atomic_load_explicit(&host_up, memory_order_relaxed)) {
		/* Contexts and resources first, then the proxy (which hangs up its connection), then vrend. */
		virgl_renderer_cleanup(&cookie_object);
		atomic_store_explicit(&host_up, false, memory_order_release);
	}
	servers_join();
	pthread_mutex_unlock(&host_lock);
}

static const struct lkl_gpu_host_ops ops = {
	.version = LKL_GPU_HOST_OPS_VERSION,
	.size = sizeof(struct lkl_gpu_host_ops),
	.get_cap_set = op_get_cap_set,
	.fill_caps = op_fill_caps,
	.ctx_create = op_ctx_create,
	.ctx_destroy = op_ctx_destroy,
	.submit_cmd = op_submit_cmd,
	.resource_create = op_resource_create,
	.resource_unref = op_resource_unref,
	.attach_iov = op_attach_iov,
	.detach_iov = op_detach_iov,
	.ctx_attach_resource = op_ctx_attach_resource,
	.ctx_detach_resource = op_ctx_detach_resource,
	.transfer_write_iov = op_transfer_write_iov,
	.transfer_read_iov = op_transfer_read_iov,
	.create_blob = op_create_blob,
	.resource_map = op_resource_map,
	.resource_unmap = op_resource_unmap,
	.context_create_fence = op_context_create_fence,
	.venus_connect = op_venus_connect,
	.set_fence_cb = op_set_fence_cb,
	.scanout_image = op_scanout_image,
	.image_release = op_image_release,
	.shutdown = ps5wl_gpu_host_stop,
};

const struct lkl_gpu_host_ops *ps5wl_gpu_host_ops(void)
{
	return &ops;
}
