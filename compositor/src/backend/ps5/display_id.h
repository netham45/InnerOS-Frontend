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

/* The base block, wherever the library's buffer puts it; NULL without one. */
static inline const uint8_t *ps5wl_edid_base(const uint8_t *raw, size_t size)
{
	static const uint8_t header[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };

	for (size_t at = 0; at + 128 <= size; ++at) {
		const uint8_t *e = raw + at;
		uint8_t sum = 0;

		if (memcmp(e + 1, header + 1, sizeof(header) - 1))
			continue;
		for (unsigned i = 0; i < 128; ++i)
			sum = (uint8_t)(sum + e[i]);
		if (!sum || !(uint8_t)(sum - e[0]))		/* as returned, or with the header byte the standard has */
			return e;
	}
	return NULL;
}

static inline bool ps5wl_display_description(const uint8_t *raw, size_t size, char *out, size_t cap)
{
	const uint8_t *e = ps5wl_edid_base(raw, size);

	if (!e)
		return false;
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

/* A detailed timing of 2160 lines or more. */
static inline bool ps5wl_edid_dtd_2160p(const uint8_t *d)
{
	return (d[0] || d[1]) && (d[5] | (unsigned)(d[7] >> 4) << 8) >= 2160;
}

/* A CTA-861 video code with 2160 lines or more. */
static inline bool ps5wl_edid_vic_2160p(uint8_t code)
{
	const unsigned vic = code >= 129 && code <= 192 ? code & 127u : code;

	return (vic >= 93 && vic <= 107) || (vic >= 114 && vic <= 120) || vic >= 194;
}

/* Whether the display has a 2160p mode, at any rate: a yes only makes ps5_video_rate_ask compare the resolutions the console really sends. */
static inline bool ps5wl_edid_has_2160p(const uint8_t *raw, size_t size)
{
	const uint8_t *e = ps5wl_edid_base(raw, size);

	if (!e)
		return false;
	for (unsigned d = 54; d <= 108; d += 18)
		if (ps5wl_edid_dtd_2160p(e + d))
			return true;
	for (const uint8_t *x = e + 128; x + 128 <= raw + size; x += 128) {
		if (x[0] != 2 || x[2] < 4 || x[2] > 127)
			continue;
		for (unsigned i = 4; i < x[2]; i += 1 + (x[i] & 31)) {
			const unsigned tag = x[i] >> 5, n = x[i] & 31;
			const bool y420 = tag == 7 && n > 1 && x[i + 1] == 14;		/* modes the display has in 4:2:0 only */

			for (unsigned v = y420 ? 2 : 1; (tag == 2 || y420) && v <= n && i + v < x[2]; ++v)
				if (ps5wl_edid_vic_2160p(x[i + v]))
					return true;
		}
		for (unsigned d = x[2]; d + 18 <= 127; d += 18)
			if (ps5wl_edid_dtd_2160p(x + d))
				return true;
	}
	return false;
}

#endif
