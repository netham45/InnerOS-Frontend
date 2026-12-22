/* The output description built from the raw EDID the console returns (backend/ps5/display_id.h). */
#undef NDEBUG
#include <assert.h>
#include <string.h>

#include "../src/backend/ps5/display_id.h"

static void seal(uint8_t *e)
{
	uint8_t sum = 0;

	for (unsigned i = 0; i < 127; ++i)
		sum = (uint8_t)(sum + e[i]);
	e[127] = (uint8_t)-sum;
}

int main(void)
{
	uint8_t raw[PS5WL_RAW_EDID_BYTES] = {0};
	char out[64];
	uint8_t *e = raw + 1;           /* found wherever the buffer puts it */

	memset(e + 1, 0xff, 6);
	e[8] = 0x4d; e[9] = 0xd9;       /* SNY */
	e[10] = 0xd9; e[11] = 0x82;
	e[72 + 3] = 0xfc;
	memcpy(e + 72 + 5, "SONY TV  *30\n", 13);
	seal(e);
	assert(ps5wl_display_description(raw, sizeof(raw), out, sizeof(out)));
	assert(!strcmp(out, "monitor:SNY:82d9:SONY TV  *30"));

	e[127]++;                       /* a block that fails its checksum is not believed */
	assert(!ps5wl_display_description(raw, sizeof(raw), out, sizeof(out)));
	e[72 + 3] = 0xfe;               /* no name descriptor: no identity */
	seal(e);
	assert(!ps5wl_display_description(raw, sizeof(raw), out, sizeof(out)));
	memset(raw, 0, sizeof(raw));
	assert(!ps5wl_display_description(raw, sizeof(raw), out, sizeof(out)));
	return 0;
}
