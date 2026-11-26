/* Host test of the compositor's GPU host init path (src/gpu_host.c, compiled unmodified): with no DRM render node and surfaceless EGL the
 * first op must bring stock virglrenderer up (virgl_renderer_init(USE_EGL | USE_SURFACELESS | ...)) and VIRGL2's capset must be non-empty.
 * Exit 0 = pass, 77 = a DRM render node exists on this machine (the precondition), anything else = failure. */
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/gpu_host.h"
#include "../src/lkl_gpu_host_ops.h"

#define VIRGL2_CAPSET 2

static int checks, failures;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static void fence_cb(void *cookie, unsigned ctx, unsigned ring, unsigned long fence)
{
	(void)cookie; (void)ctx; (void)ring; (void)fence;
}

static int has_render_node(void)
{
	DIR *dir = opendir("/dev/dri");
	if (!dir)
		return 0;
	int found = 0;
	for (struct dirent *e; (e = readdir(dir));)
		if (!strncmp(e->d_name, "renderD", 7))
			found = 1;
	closedir(dir);
	return found;
}

int main(void)
{
	if (has_render_node()) {
		fprintf(stderr, "SKIP: /dev/dri/renderD* exists; this test is for a machine without a DRM node (the console)\n");
		return 77;
	}
	const struct lkl_gpu_host_ops *ops = ps5wl_gpu_host_ops();
	CHECK(ops && ops->version == LKL_GPU_HOST_OPS_VERSION && ops->size == sizeof(*ops));
	if (!ops)
		return 1;
	ops->set_fence_cb(fence_cb, NULL);

	unsigned max_ver = 0, max_size = 0;
	/* The first op initialises virglrenderer on this thread (the stand-in for the core's GL thread). */
	const int rc = ops->get_cap_set(VIRGL2_CAPSET, &max_ver, &max_size);
	printf("get_cap_set(VIRGL2): rc=%d max_ver=%u max_size=%u\n", rc, max_ver, max_size);
	CHECK(rc == 0);
	CHECK(max_size > 0);
	if (rc == 0 && max_size > 0) {
		void *caps = calloc(1, max_size);
		CHECK(caps != NULL);
		if (caps) {
			ops->fill_caps(VIRGL2_CAPSET, max_ver, caps);
			unsigned char zero[16] = {0};
			CHECK(memcmp(caps, zero, sizeof(zero)) != 0 || max_size > sizeof(zero)); /* filled, not left zeroed */
			unsigned nonzero = 0;
			for (unsigned i = 0; i < max_size; i++)
				nonzero += ((unsigned char *)caps)[i] != 0;
			CHECK(nonzero > 0);
			free(caps);
		}
	}
	ops->shutdown();
	printf("%s: %d checks, %d failures\n", failures ? "FAIL" : "ok", checks, failures);
	return failures ? 1 : 0;
}
