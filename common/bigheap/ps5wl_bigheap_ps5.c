/* The page heap over the title's flexible memory, mapped at fixed addresses inside one reserved range.  A unit given back is replaced by a reservation in the
 * same range, so the range never has a gap another mapping could take.  Only the console builds this file. */
#ifdef PS5WL_PS5
#include "ps5wl_bigheap.h"

#include <stdint.h>

int32_t sceKernelReserveVirtualRange(void **address, size_t length, int flags, size_t alignment);
int32_t sceKernelMapFlexibleMemory(void **address, size_t length, int protection, int flags);
int32_t sceKernelReleaseFlexibleMemory(void *address, size_t length);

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

/* Mapped into the reservation, released and reserved again on the way back. */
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

const struct ps5wl_bigheap_backend ps5wl_bigheap_ps5_flexible_backend = { .reserve = ps5_reserve, .commit = ps5_flexible_commit, .decommit = ps5_flexible_decommit };
#endif
