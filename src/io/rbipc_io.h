/**
 * @file rbipc_io.h
 * @brief Internal I/O pipeline helpers, address calculations, and prefetching.
 * @details This header defines inline subroutines for fast slot address
 * calculation, CPU cache prefetching for sequential write and read tickets, and
 * memory alignment hints for the compiler optimizer.
 */

#ifndef RBIPC_IO_H
#define RBIPC_IO_H

#include "rbipc.h"
#include "rbipc_internal.h"
#include "rbipc_attr.h"

/**
 * @brief Per-thread FastForward shadow ticket cache entry keyed by monotonic
 *        @c ring->handle_id (ABA-free across handle/mmap reuse).
 *
 * @details Eliminates cross-producer and cross-consumer false sharing on
 *          @c ring->cached_read_ticket / @c cached_write_ticket when multiple
 *          threads share a single @ref rbipc_ring_t handle.
 */
typedef struct {
    uint64_t handle_id;
    uint64_t cached_read_ticket;
    uint64_t cached_write_ticket;
    uint32_t read_chase_streak;
    uint32_t pad;
} rbipc_tls_shadow_t;

#define RBIPC_TLS_SHADOW_SLOTS 4U

RBIPC_INLINE rbipc_tls_shadow_t *rbipc_io_tls_shadow(const rbipc_ring_t *ring) {
    static RBIPC_THREAD_LOCAL rbipc_tls_shadow_t
        s_shadow[RBIPC_TLS_SHADOW_SLOTS] = RBIPC_ZERO_INIT;
    uint64_t hid = ring->handle_id;
    rbipc_tls_shadow_t *entry = &s_shadow[hid & (RBIPC_TLS_SHADOW_SLOTS - 1U)];
    if (RBIPC_UNLIKELY(entry->handle_id != hid)) {
        entry->handle_id = hid;
        entry->cached_read_ticket = 0ULL;
        entry->cached_write_ticket = 0ULL;
        entry->read_chase_streak = 0U;
    }
    return entry;
}

/**
 * @brief Calculates the zero-copy virtual address for a given ticket's slot
 * data buffer.
 * @details Computes the slot index using bitwise AND with the capacity mask
 *          (@c ticket & @c capacity_mask) and offsets into the
 *          cacheline-aligned shared data memory base pointer.
 *
 * @param[in] ring   Pointer to the active ring runtime handle.
 * @param[in] ticket Monotonic ticket value identifying the target slot.
 *
 * @return Direct pointer in virtual memory to the beginning of the slot's data
 * buffer.
 */
RBIPC_INLINE RBIPC_PURE void *rbipc_io_calc_slot_ptr(const rbipc_ring_t *ring,
                                                     uint64_t ticket) {
    /* Payload slots are already aligned to RBIPC_CACHE_LINE (zero false
     * sharing); keep data_map linear even under RBIPC_FLAG_CACHE_REMAP to
     * preserve hardware stream prefetching, TLB locality, and 2x VMem
     * wrap-around continuity. */
    uint32_t idx = (uint32_t)(ticket & (uint64_t)ring->cached_capacity_mask);
    void *data_map = RBIPC_ASSUME_ALIGNED(ring->data_map, RBIPC_CACHE_LINE);
    return (char *)data_map + ((size_t)idx * ring->cached_slot_size);
}

/**
 * @brief Attempt to atomically advance write ticket by @p count.
 *
 * @param[in,out] hdr   Pointer to shared memory header.
 * @param[in,out] t     Pointer to expected ticket value, updated on failure.
 * @param[in]     count Number of tickets to advance.
 * @return true if CAS succeeded; false otherwise.
 */
RBIPC_INLINE bool rbipc_io_try_claim_write_ticket(
    rbipc_shm_header_t *RBIPC_RESTRICT hdr, uint64_t *RBIPC_RESTRICT t,
    uint32_t count) {
    return atomic_compare_exchange_weak_explicit(
        &hdr->write_ticket, t, *t + (uint64_t)count, memory_order_acq_rel,
        memory_order_relaxed);
}

/**
 * @brief Attempt to atomically advance read ticket by @p count.
 *
 * @param[in,out] hdr   Pointer to shared memory header.
 * @param[in,out] t     Pointer to expected ticket value, updated on failure.
 * @param[in]     count Number of tickets to advance.
 * @return true if CAS succeeded; false otherwise.
 */
RBIPC_INLINE bool rbipc_io_try_claim_read_ticket(
    rbipc_shm_header_t *RBIPC_RESTRICT hdr, uint64_t *RBIPC_RESTRICT t,
    uint32_t count) {
    return atomic_compare_exchange_weak_explicit(
        &hdr->read_ticket, t, *t + (uint64_t)count, memory_order_acq_rel,
        memory_order_relaxed);
}

/**
 * @brief Prefetches future slot metadata and payload memory lines into CPU
 * cache for writing.
 * @details Issues @c __builtin_prefetch for the slot descriptor with write
 * intent (@c rw=1) and high temporal locality (@c locality=3), and for the
 * payload buffer with moderate temporal locality (@c locality=1). This
 * mitigates LLC misses on upcoming writes.
 *
 * @param[in] ring        Pointer to the ring handle.
 * @param[in] next_ticket The upcoming write ticket scheduled for subsequent
 * reservation.
 */
RBIPC_INLINE void rbipc_io_prefetch_write_next(const rbipc_ring_t *ring,
                                               uint64_t next_ticket) {
    uint32_t idx = rbipc_ring_slot_idx(ring, next_ticket);
    if (RBIPC_UNLIKELY(ring->is_soa && ring->is_trusted)) {
        RBIPC_PREFETCH(&ring->soa_seqs[idx], RBIPC_PREFETCH_WRITE,
                       RBIPC_PREFETCH_LOCALITY_HIGH);
        if (!ring->is_packed) {
            RBIPC_PREFETCH(&ring->soa_lens[idx], RBIPC_PREFETCH_WRITE,
                           RBIPC_PREFETCH_LOCALITY_HIGH);
        }
    } else {
        RBIPC_PREFETCH(&ring->slots[idx], RBIPC_PREFETCH_WRITE,
                       RBIPC_PREFETCH_LOCALITY_HIGH);
    }
    void *data_map = RBIPC_ASSUME_ALIGNED(ring->data_map, RBIPC_CACHE_LINE);
    RBIPC_PREFETCH((char *)data_map + ((size_t)idx * ring->cached_slot_size),
                   RBIPC_PREFETCH_WRITE, RBIPC_PREFETCH_LOCALITY_LOW);
}

/**
 * @brief Prefetches future slot metadata and payload memory lines into CPU
 * cache for reading.
 * @details Issues @c __builtin_prefetch for the slot descriptor with read
 * intent (@c rw=0) and high temporal locality (@c locality=3), and for the
 * payload buffer with moderate temporal locality (@c locality=1).
 *
 * @param[in] ring        Pointer to the ring handle.
 * @param[in] next_ticket The upcoming read ticket scheduled for subsequent
 * acquisition.
 */
RBIPC_INLINE void rbipc_io_prefetch_read_next(const rbipc_ring_t *ring,
                                              uint64_t next_ticket) {
    uint32_t idx = rbipc_ring_slot_idx(ring, next_ticket);
    if (RBIPC_UNLIKELY(ring->is_soa && ring->is_trusted)) {
        RBIPC_PREFETCH(&ring->soa_seqs[idx], RBIPC_PREFETCH_READ,
                       RBIPC_PREFETCH_LOCALITY_HIGH);
        if (!ring->is_packed) {
            RBIPC_PREFETCH(&ring->soa_lens[idx], RBIPC_PREFETCH_READ,
                           RBIPC_PREFETCH_LOCALITY_HIGH);
        }
    } else {
        RBIPC_PREFETCH(&ring->slots[idx], RBIPC_PREFETCH_READ,
                       RBIPC_PREFETCH_LOCALITY_HIGH);
    }
    const void *data_map =
        RBIPC_ASSUME_ALIGNED(ring->data_map, RBIPC_CACHE_LINE);
    RBIPC_PREFETCH(
        (const char *)data_map + ((size_t)idx * ring->cached_slot_size),
        RBIPC_PREFETCH_READ, RBIPC_PREFETCH_LOCALITY_LOW);
}

/**
 * @brief Internal write commit for cooperative wait-free helpers.
 *
 * @details Publishes a slot payload without invoking @ref rbipc_mpk_deny_write
 *          (which belongs to the reserving thread's PKRU scope) or recursively
 *          re-entering @ref rbipc_waitfree_cooperative_help().
 */
RBIPC_NODISCARD RBIPC_INTERNAL RBIPC_LEAF int rbipc_commit_write_nohelp(
    rbipc_ring_t *RBIPC_RESTRICT ring, uint64_t ticket, uint32_t written_len);

#endif /* RBIPC_IO_H */
