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

	/* What a console returned: block count 2, then a base block whose first header byte is 1. */
	static const char seen[] = "0201ffffffffffff0006d8360000000000101c010380a05a780aee91a3544c99260f50542108008180d1c001010101010101010101010108e80030f2705a80b0"
				   "588a0040846300001e6fc200a0a0a055503020350040846300001e000000fc004156542047433537330a202020000000fd0018781eff77000a20202020202001"
				   "91";
	for (unsigned i = 0; 2 * i + 1 < sizeof(seen); ++i) {
		unsigned v;
		assert(sscanf(seen + 2 * i, "%2x", &v) == 1);
		raw[i] = (uint8_t)v;
	}
	assert(ps5wl_display_description(raw, sizeof(raw), out, sizeof(out)));
	assert(!strcmp(out, "monitor:AVX:0036:AVT GC573"));
	assert(ps5wl_edid_has_2160p(raw, sizeof(raw)));         /* its first timing is 3840x2160 */

	/* 2160p only as a CTA video code, and only in the 4:2:0 list. */
	memset(raw, 0, sizeof(raw));
	assert(!ps5wl_edid_has_2160p(raw, sizeof(raw)));
	memset(e + 1, 0xff, 6);
	seal(e);
	e[128] = 2; e[128 + 2] = 4 + 3 + 3;
	e[128 + 4] = 2 << 5 | 2; e[128 + 5] = 0x80 | 16; e[128 + 6] = 63;               /* 1080p60, 1080p120 */
	e[128 + 7] = 7 << 5 | 2; e[128 + 8] = 14; e[128 + 9] = 16;
	assert(!ps5wl_edid_has_2160p(raw, sizeof(raw)));
	e[128 + 9] = 97;
	assert(ps5wl_edid_has_2160p(raw, sizeof(raw)));
	e[128 + 9] = 16; e[128 + 6] = 97;
	assert(ps5wl_edid_has_2160p(raw, sizeof(raw)));
	return 0;
}
