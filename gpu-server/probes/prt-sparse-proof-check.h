/* SPDX-License-Identifier: MIT
 * The standalone GPU proof and the host PRT model use the same verdict. */
#ifndef PS5WL_PRT_SPARSE_PROOF_CHECK_H
#define PS5WL_PRT_SPARSE_PROOF_CHECK_H

#include <stdbool.h>
#include <stdint.h>

struct ps5_prt_observation {
    uint32_t unbound_code, unbound_value;
    uint32_t after_store_code, after_store_value;
    uint32_t bound_code, bound_value;
    uint32_t bound_roundtrip_code, bound_roundtrip_value;
    uint32_t unbound_resident, after_store_resident;
    uint32_t bound_resident, bound_roundtrip_resident;
};

static inline bool
ps5_prt_proof_pass(bool ran, const struct ps5_prt_observation *v)
{
    return ran && !v->unbound_value && !v->after_store_value &&
           !v->unbound_resident && !v->after_store_resident &&
           v->bound_resident && v->bound_value == UINT32_C(0x8137ab51) &&
           v->bound_roundtrip_resident &&
           v->bound_roundtrip_value == UINT32_C(0x59173ad2);
}

#endif
