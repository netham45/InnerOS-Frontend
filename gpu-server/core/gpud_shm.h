/* SPDX-License-Identifier: MIT */
#ifndef PS5WL_GPUD_SHM_H
#define PS5WL_GPUD_SHM_H

#include <stdbool.h>
#include <stdint.h>

/* A successful hold borrows the native mapping, not the caller's fd. */
void *gpud_shared_map_retain(int fd, uint64_t size, const void **address);
void gpud_shared_map_release(void *hold);

/* Opt-in while the same-device PRIME contract is being qualified. */
bool gpud_venus_linear_enabled(void);

/* Acquire admission before native allocation. Successful PS5 exports keep
 * the charge until the last mapped reference, not merely until vkFreeMemory. */
bool gpud_venus_linear_reserve(uint64_t size);
void gpud_venus_linear_settle(uint64_t size, bool allocated);
void gpud_venus_linear_release(uint64_t size);
enum gpud_linear_charge { GPUD_LINEAR_REFUSED, GPUD_LINEAR_STAYS_VK, GPUD_LINEAR_MAP_OWNS };
enum gpud_linear_charge gpud_venus_linear_transfer(int fd, uint64_t size);

#endif
