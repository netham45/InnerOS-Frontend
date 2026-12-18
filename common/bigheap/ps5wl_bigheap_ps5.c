/* Console backend of the large-block heap: direct memory of the type and protection the gpud thread stacks and the virgl iov storage already use
 * (gpu-server/core/gpud_threads.c stack_map: allocate from the whole pool, map with a kernel-chosen address).  Only the console builds this file. */
#ifdef PS5WL_PS5
#include "ps5wl_bigheap.h"

#include <stdint.h>

int64_t sceKernelGetDirectMemorySize(void);
int32_t sceKernelAllocateDirectMemory(int64_t search_start, int64_t search_end, size_t length, size_t alignment, int type, int64_t *physical);
int32_t sceKernelMapDirectMemory(void **address, size_t length, int protection, int flags, int64_t direct_start, size_t alignment);
int32_t sceKernelReleaseDirectMemory(int64_t start, size_t length);
int32_t sceKernelMunmap(void *address, size_t length);
int32_t sceKernelAvailableDirectMemorySize(int64_t search_start, int64_t search_end, size_t alignment, int64_t *physical_start, size_t *available);

#define BIGHEAP_DIRECT_TYPE 12
#define BIGHEAP_DIRECT_PROT 0x33
#define BIGHEAP_ALIGN ((size_t)(2u << 20))

static int ps5_map(size_t len, void **base, uint64_t *cookie)
{
	const int64_t pool = sceKernelGetDirectMemorySize();
	int64_t physical = 0;
	if (pool <= 0 || sceKernelAllocateDirectMemory(0, pool, len, BIGHEAP_ALIGN, BIGHEAP_DIRECT_TYPE, &physical))
		return -1;
	void *at = NULL;
	if (sceKernelMapDirectMemory(&at, len, BIGHEAP_DIRECT_PROT, 0, physical, BIGHEAP_ALIGN)) {
		(void)sceKernelReleaseDirectMemory(physical, len);
		return -1;
	}
	*base = at;
	*cookie = (uint64_t)physical;
	return 0;
}

static void ps5_unmap(void *base, size_t len, uint64_t cookie)
{
	(void)sceKernelMunmap(base, len);
	(void)sceKernelReleaseDirectMemory((int64_t)cookie, len);
}

static uint64_t ps5_headroom(void)
{
	const int64_t pool = sceKernelGetDirectMemorySize();
	int64_t start = 0;
	size_t largest = 0;
	return pool > 0 && !sceKernelAvailableDirectMemorySize(0, pool, 16384, &start, &largest) ? largest : 0;
}

const struct ps5wl_bigheap_backend ps5wl_bigheap_ps5_backend = { ps5_map, ps5_unmap, ps5_headroom };
#endif
