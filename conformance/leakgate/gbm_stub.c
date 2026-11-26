/* The host build of the stock libvirglrenderer.a (deps/virglrenderer/build.sh host: platforms=auto) references libgbm, which the pinned build
 * container does not carry.  gpu_host.c initialises vrend with VIRGL_RENDERER_USE_SURFACELESS, so no gbm path runs (the PS5 build is built
 * with platforms=[] and has no gbm at all).  These definitions only satisfy the link; a call is reported and fatal, so a gbm use can never
 * pass unnoticed. */
#include <stdio.h>
#include <stdlib.h>

#define GBM_STUB(ret, name)                                                           \
	ret name(void)                                                               \
	{                                                                            \
		fprintf(stderr, "leakgate: unexpected call of " #name " (gbm stub)\n"); \
		abort();                                                             \
	}

GBM_STUB(int, gbm_bo_get_format)
GBM_STUB(int, gbm_bo_get_height)
GBM_STUB(int, gbm_bo_get_width)
GBM_STUB(void *, gbm_create_device)
GBM_STUB(void, gbm_device_destroy)
GBM_STUB(int, gbm_device_get_fd)
