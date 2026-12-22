/* Which controller is behind a pad handle, and the name the guest's device gets for it.
 *
 * scePadGetDeviceId(handle) gives the device id scePadGetDeviceInfo takes; its record carries the USB vendor and product ids at bytes 16
 * and 18 (layout as used by PoorDS4, payload/source_device_discovery.h).  A controller that is not listed here has no name of its own:
 * the core calls it "InnerOS Controller". */
#ifndef PS5WL_PAD_MODEL_H
#define PS5WL_PAD_MODEL_H

#include <stddef.h>
#include <stdint.h>

#define PS5WL_PAD_INFO_BYTES 512u       /* room for the library's record (at least 0x88 bytes are used) */

struct ps5wl_pad_ids {
	uint16_t vendor, product;
};

static inline struct ps5wl_pad_ids ps5wl_pad_info_ids(const uint8_t info[PS5WL_PAD_INFO_BYTES])
{
	return (struct ps5wl_pad_ids){ (uint16_t)(info[16] | info[17] << 8), (uint16_t)(info[18] | info[19] << 8) };
}

static inline int ps5wl_pad_is_ds4(struct ps5wl_pad_ids ids)
{
	return ids.vendor == 0x054c && (ids.product == 0x05c4 || ids.product == 0x09cc || ids.product == 0x0ba0);
}

/* The record is the kernel's pad entry from its transport byte on (10.60): byte 0 the transport (1 = Bluetooth), bytes 8..15 the
 * controller's Bluetooth address.  0: not on Bluetooth. */
#define PS5WL_PAD_INFO_BLUETOOTH 1u
static inline uint64_t ps5wl_pad_info_bt_addr(const uint8_t info[PS5WL_PAD_INFO_BYTES])
{
	uint64_t addr = 0;

	if (info[0] != PS5WL_PAD_INFO_BLUETOOTH)
		return 0;
	for (unsigned i = 0; i < 8; i++)
		addr |= (uint64_t)info[8 + i] << (8 * i);
	return addr;
}

/* NULL: unknown. */
static inline const char *ps5wl_pad_model_name(struct ps5wl_pad_ids ids)
{
	if (ids.vendor != 0x054c)
		return NULL;
	switch (ids.product) {
	case 0x0ce6: return "DualSense Wireless Controller";
	case 0x0df2: return "DualSense Edge Wireless Controller";
	case 0x05c4:
	case 0x09cc:
	case 0x0ba0: return "DualShock 4 Wireless Controller";
	case 0x0e5f: return "Access Controller";
	default: return NULL;
	}
}

#endif
