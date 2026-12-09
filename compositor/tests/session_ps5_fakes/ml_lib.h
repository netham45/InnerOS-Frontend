/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef PS5WL_SESSION_TEST_ML_LIB_H
#define PS5WL_SESSION_TEST_ML_LIB_H

#include <stdint.h>
#include <ps5/kernel.h>

/* Host session tests link their own fake loader; no payload SDK is needed. */
int ml_attach(void);
int ml_detach(void);
uint64_t ml_fw_table_kernel(void);
uint64_t ml_dispatch(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3,
                     uint64_t a4, uint64_t a5, uint64_t *rdx_out,
                     unsigned char *carry);

#endif
