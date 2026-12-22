/* The connected TV's or monitor's identity, from the EDID sceVideoOutGetHdmiRawEdid_ returns (firmware 10.60: a 513-byte buffer: a block
 * count, then the blocks).  Seen on a console (an AVerMedia capture card): the first header byte is 1, not 0, and the block's checksum
 * holds with it, so that byte is not tested.
 *
 * The result is the output's description, "monitor:PPP:XXXX:name" (PNP manufacturer id, product code in hex, monitor name descriptor):
 * the core builds the guest's EDID identity from it.  An EDID without a readable name gives none. */
#ifndef PS5WL_DISPLAY_ID_H
#define PS5WL_DISPLAY_ID_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define PS5WL_RAW_EDID_BYTES 513u

static inline bool ps5wl_display_description(const uint8_t *raw, size_t size, char *out, size_t cap)
{
	static const uint8_t header[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };

	/* The base block, wherever the library's buffer puts it. */
	for (size_t at = 0; at + 128 <= size; ++at) {
		const uint8_t *e = raw + at;
		uint8_t sum = 0;

		if (memcmp(e + 1, header + 1, sizeof(header) - 1))
			continue;
		for (unsigned i = 0; i < 128; ++i)
			sum = (uint8_t)(sum + e[i]);
		if (sum && (uint8_t)(sum - e[0]))		/* as returned, or with the header byte the standard has */
			continue;
		const unsigned mfg = (unsigned)e[8] << 8 | e[9];
		char pnp[4] = { 0 };

		for (unsigned i = 0; i < 3; ++i) {
			pnp[i] = (char)('@' + ((mfg >> (10 - 5 * i)) & 31));
			if (pnp[i] < 'A' || pnp[i] > 'Z')
				return false;
		}
		for (unsigned d = 54; d <= 108; d += 18) {
			if (e[d] || e[d + 1] || e[d + 2] || e[d + 3] != 0xfc)
				continue;
			char name[14] = { 0 };
			unsigned n = 0;

			while (n < 13 && e[d + 5 + n] >= 0x20 && e[d + 5 + n] < 0x7f) {
				name[n] = (char)e[d + 5 + n];
				++n;
			}
			while (n && name[n - 1] == ' ')
				name[--n] = 0;
			if (!n)
				return false;
			const int len = snprintf(out, cap, "monitor:%s:%04x:%s", pnp, (unsigned)(e[10] | e[11] << 8), name);
			return len > 0 && (size_t)len < cap;
		}
		return false;
	}
	return false;
}

#endif
