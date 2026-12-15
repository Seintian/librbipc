/**
 * @file rbipc_abi_v3.h
 * @brief Shared-memory wire ABI v3 geometry invariants and layout calculators.
 *
 * @details Enforces compile-time structural invariants for ABI v3
 *          (@c rbipc_shm_header_t = 12 * RBIPC_CACHE_LINE with 2x cache-line
 *          separation between @c write_ticket and @c read_ticket, dedicated
 *          Line 11 coordination fields @c eventfd_signaled,
 *          @c active_help_requests, @c uintr_waiter_mask, and
 *          @c uintr_peer_count, and @c rbipc_slot_t = RBIPC_CACHE_LINE) and
 *          computes control-region offsets for SoA sequence/length arrays.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_ABI_V3_H
#define RBIPC_ABI_V3_H

#include "rbipc.h"
#include "rbipc_attr.h"
#include "rbipc_cstd.h"

#include <stddef.h>
#include <stdint.h>

#define RBIPC_ABI_V3_VERSION 3U
#define RBIPC_ABI_V3_HEADER_LINES 12U

RBIPC_STATIC_ASSERT(
    sizeof(rbipc_shm_header_t) ==
        ((size_t)RBIPC_ABI_V3_HEADER_LINES * (size_t)RBIPC_CACHE_LINE),
    "ABI v3: rbipc_shm_header_t must span exactly 12 cache lines");
RBIPC_STATIC_ASSERT(sizeof(rbipc_slot_t) == (size_t)RBIPC_CACHE_LINE,
                    "ABI v3: rbipc_slot_t must span exactly 1 cache line");
RBIPC_STATIC_ASSERT(
    (offsetof(rbipc_shm_header_t, read_ticket) -
     offsetof(rbipc_shm_header_t, write_ticket)) >=
        ((size_t)2U * (size_t)RBIPC_CACHE_LINE),
    "ABI v3: hot tickets must be separated by at least 2 cache lines");
RBIPC_STATIC_ASSERT(
    offsetof(rbipc_shm_header_t, eventfd_signaled) ==
        ((size_t)11U * (size_t)RBIPC_CACHE_LINE),
    "ABI v3: coordination fields must start on dedicated cache line 11");

/**
 * @brief Compute cache-line-aligned ABI v3 SoA sequence and length array
 *        pointers within the shared-memory control region.
 *
 * @details Control region order:
 *          @c header -> @c slots -> [@c help_slots] -> [@c soa_seqs ->
 *          @c soa_lens].
 */
RBIPC_INLINE void rbipc_abi_v3_calc_soa_ptrs(
    rbipc_slot_t *slots, uint32_t capacity, size_t help_bytes,
    RBIPC_ATOMIC(uint64_t) * *out_seqs, RBIPC_ATOMIC(uint32_t) * *out_lens) {
    size_t soa_off = ((size_t)capacity * sizeof(rbipc_slot_t)) + help_bytes;
    size_t seq_bytes =
        (((size_t)capacity * sizeof(uint64_t)) + (RBIPC_CACHE_LINE - 1U)) &
        ~((size_t)RBIPC_CACHE_LINE - 1U);
    RBIPC_ATOMIC(uint64_t) *seqs =
        (RBIPC_ATOMIC(uint64_t) *)((char *)slots + soa_off);
    *out_seqs = seqs;
    *out_lens = (RBIPC_ATOMIC(uint32_t) *)((char *)seqs + seq_bytes);
}

#endif /* RBIPC_ABI_V3_H */
