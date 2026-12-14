/**
 * @file rbipc_abi.h
 * @brief Versioned shared-memory wire ABI abstraction facade.
 *
 * @details Centralizes wire-ABI version validation and dispatches layout
 *          calculators to the active ABI module (@ref rbipc_abi_v2.h). Future
 *          wire revisions (v3+) can be registered here for clean negotiation
 *          on @ref rbipc_attach().
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_ABI_H
#define RBIPC_ABI_H

#include "rbipc_abi_v2.h"

/**
 * @brief Query whether a shared-memory header wire version is supported by
 *        this build.
 */
RBIPC_NODISCARD RBIPC_INLINE bool rbipc_abi_version_supported(
    uint32_t version) {
    return version == RBIPC_ABI_V2_VERSION;
}

/**
 * @brief Dispatch SoA sequence and length pointer calculation for the active
 *        wire ABI.
 */
RBIPC_INLINE void rbipc_calc_soa_ptrs(rbipc_slot_t *slots, uint32_t capacity,
                                      size_t help_bytes,
                                      RBIPC_ATOMIC(uint64_t) * *out_seqs,
                                      RBIPC_ATOMIC(uint32_t) * *out_lens) {
    rbipc_abi_v2_calc_soa_ptrs(slots, capacity, help_bytes, out_seqs, out_lens);
}

#endif /* RBIPC_ABI_H */
