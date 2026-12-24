/* Console backends of the page heaps: direct memory of the type and protection the gpud thread stacks already use (gpu-server/core/gpud_threads.c), and the
 * title's flexible memory, both mapped at fixed addresses inside one reserved range.  A unit given back is replaced by a reservation in the same range, so the
 * range never has a gap another mapping could take.  Only the console builds this file. */
#ifdef PS5WL_PS5
#include "ps5wl_bigheap.h"

#include <stdint.h>

int64_t sceKernelGetDirectMemorySize(void);
int32_t sceKernelAllocateDirectMemory(int64_t search_start, int64_t search_end, size_t length, size_t alignment, int type, int64_t *physical);
int32_t sceKernelMapDirectMemory(void **address, size_t length, int protection, int flags, int64_t direct_start, size_t alignment);
int32_t sceKernelReleaseDirectMemory(int64_t start, size_t length);
int32_t sceKernelReserveVirtualRange(void **address, size_t length, int flags, size_t alignment);
int32_t sceKernelMapFlexibleMemory(void **address, size_t length, int protection, int flags);
int32_t sceKernelReleaseFlexibleMemory(void *address, size_t length);

#define BIGHEAP_DIRECT_TYPE 12
#define BIGHEAP_DIRECT_PROT 0x33
#define BIGHEAP_MAP_FIXED 0x10
#define BIGHEAP_FLEXIBLE_PROT 0x03   /* CPU read/write */

static int ps5_reserve(size_t len, void **base)
{
	void *at = NULL;
	if (sceKernelReserveVirtualRange(&at, len, 0, PS5WL_BIGHEAP_UNIT) || !at)
		return -1;
	*base = at;
	return 0;
}

static int ps5_commit(void *at, size_t len, uint64_t *cookie)
{
	const int64_t pool = sceKernelGetDirectMemorySize();
	int64_t physical = 0;
	if (pool <= 0 || sceKernelAllocateDirectMemory(0, pool, len, PS5WL_BIGHEAP_UNIT, BIGHEAP_DIRECT_TYPE, &physical))
		return -1;
	void *va = at;
	if (sceKernelMapDirectMemory(&va, len, BIGHEAP_DIRECT_PROT, BIGHEAP_MAP_FIXED, physical, PS5WL_BIGHEAP_UNIT) || va != at) {
		(void)sceKernelReleaseDirectMemory(physical, len);
		return -1;
	}
	*cookie = (uint64_t)physical;
	return 0;
}

static int ps5_decommit(void *at, size_t len, uint64_t cookie)
{
	void *va = at;
	if (sceKernelReserveVirtualRange(&va, len, BIGHEAP_MAP_FIXED, PS5WL_BIGHEAP_PAGE) || va != at)
		return -1;   /* still mapped: the heap keeps the unit */
	(void)sceKernelReleaseDirectMemory((int64_t)cookie, len);
	return 0;
}

/* Flexible memory: mapped into the reservation, released and reserved again on the way back. */
static int ps5_flexible_commit(void *at, size_t len, uint64_t *cookie)
{
	void *va = at;
	if (sceKernelMapFlexibleMemory(&va, len, BIGHEAP_FLEXIBLE_PROT, BIGHEAP_MAP_FIXED) || va != at)
		return -1;
	*cookie = 0;
	return 0;
}

static int ps5_flexible_decommit(void *at, size_t len, uint64_t cookie)
{
	(void)cookie;
	void *va = at;
	if (sceKernelReleaseFlexibleMemory(at, len))
		return -1;   /* still mapped: the heap keeps the unit */
	if (sceKernelReserveVirtualRange(&va, len, BIGHEAP_MAP_FIXED, PS5WL_BIGHEAP_PAGE) || va != at) {
		va = at;   /* the range must not keep a hole: the unit goes back to the heap as it was */
		return sceKernelMapFlexibleMemory(&va, len, BIGHEAP_FLEXIBLE_PROT, BIGHEAP_MAP_FIXED) == 0 && va == at ? -1 : 0;
	}
	return 0;
}

const struct ps5wl_bigheap_backend ps5wl_bigheap_ps5_direct_backend = { ps5_reserve, ps5_commit, ps5_decommit };
const struct ps5wl_bigheap_backend ps5wl_bigheap_ps5_flexible_backend = { ps5_reserve, ps5_flexible_commit, ps5_flexible_decommit };
#endif
