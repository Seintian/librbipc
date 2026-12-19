/**
 * @file rbipc_internal.h
 * @brief Internal runtime handle definitions, bounded string utilities, and
 * handle invariants.
 *
 * @details Defines the concrete representation of the opaque @ref rbipc_ring_t
 * type, encapsulates defensive bounded memory copying, and provides internal
 * invariant validators.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_INTERNAL_H
#define RBIPC_INTERNAL_H

#include "rbipc.h"
#include "rbipc_abi.h"
#include "rbipc_attr.h"
#include "rbipc_cstd.h"
#include "rbipc_math.h"
#include "rbipc_predicate.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/**
 * @struct rbipc_ring
 * @brief Concrete process-local runtime handle for an attached ring buffer
 * instance.
 * @details Manages virtual address space mappings, file descriptors, and cached
 * metadata for a specific process attachment. Created via @ref rbipc_create or
 * @ref rbipc_attach.
 */
struct rbipc_ring {
    int fd; /**< Open file descriptor referencing the underlying shared memory
               object. */
    char name[NAME_MAX + 1]; /**< POSIX shared memory name (empty string if
                                anonymous memfd). */

    rbipc_shm_header_t *hdr; /**< Direct virtual address pointer to shared
                                memory control header. */
    rbipc_slot_t *slots; /**< Direct virtual address pointer to slot descriptor
                            control array. */
    void *ctrl_map; /**< Base virtual memory address of the metadata mapping
                       (header + slots). */
    size_t ctrl_map_size; /**< Exact byte size of the mapped metadata region
                             (page-aligned). */
    void *data_map;   /**< Base virtual memory address of the contiguous shared
                         memory payload buffer (1x linear for slot rings, 2x for
                         stream mirrors). */
    size_t data_size; /**< Byte size of a single circular data buffer (half of
                         @ref data_map reservation). */
    uint32_t roles;  /**< Bitmask of participant role flags (PRODUCER, CONSUMER,
                        MONITOR). */
    bool is_creator; /**< True if this process created the ring buffer; false if
                        attached. */
    pid_t cached_pid; /**< Cached process PID to avoid redundant getpid() system
                         calls during reservations. */
    uint32_t cached_capacity_mask; /**< Cached immutable capacity mask (capacity
                                      - 1) for fast modulo indexing. */
    uint32_t cached_capacity;      /**< Cached immutable ring slot capacity. */
    uint32_t cached_slot_size; /**< Cached immutable maximum slot payload size
                                  in bytes. */
    RBIPC_ATOMIC(uint32_t)
    wait_policy; /**< Wait and backoff synchronization
           policy (RBIPC_WAIT_ADAPTIVE (default),
           RBIPC_WAIT_ZERO_SPIN, or RBIPC_WAIT_HW_MONITOR).
           Atomic (M-f): rbipc_set_wait_policy may run
           concurrently with waiters reading the policy
           on other threads. */
    RBIPC_ATOMIC(int)
    event_fd;          /**< Bound eventfd descriptor for epoll reactor
                            integration (-1 if disabled). Atomic (M-g):
                            concurrent first-time rbipc_enable_eventfd
                            calls race the create-and-install; the
                            loser closes its descriptor instead of
                            leaking it. */
    bool owns_eventfd; /**< True if this ring handle created the eventfd and
                          should close it on detach. */
    bool is_trusted;   /**< True if ring operates in Tier 2 trusted mode (pure
                          Vyukov sequence turns). */
    bool is_packed;    /**< True if ring operates in Tier 3 64-bit packed
                          descriptor mode. */
    bool is_hugetlb; /**< True if ring memory is backed by HugeTLB 2MB pages. */
    bool is_wait_free; /**< True if ring operates in Bounded Wait-Free Helping
                          mode (wCQ). */
    bool is_isolated;  /**< True if ring operates with Intel MPK and mseal
                          isolation. */
    bool is_cxl; /**< True if ring operates over a CXL DAX memory fabric. */
    bool is_soa; /**< True if ring uses ABI v3 SoA contiguous sequence array. */
    bool is_cache_remapped;   /**< True if ring uses SCQ Cache_Remap index
                                 permutation. */
    uint8_t remap_shift_hi;   /**< Precomputed high shift for Cache_Remap
                                 (0 when disabled or cap < 2 * entries/line). */
    uint8_t remap_shift_lo;   /**< Precomputed low shift = log2(CL / 8). */
    uint32_t remap_line_mask; /**< Precomputed (1U << remap_shift_hi) - 1U. */
    RBIPC_ATOMIC(uint64_t) * soa_seqs; /**< Contiguous 8B sequence array (when
                                    is_soa). */
    RBIPC_ATOMIC(uint32_t) * soa_lens; /**< Contiguous 4B length array (when
                                    is_soa). */
    int data_pkey; /**< Hardware protection key for data payload buffer (-1 if
                      unused). */
    bool
        is_sealed; /**< True if ctrl/data VMAs were permanently sealed via Linux
                      mseal(2) and therefore can no longer be munmap()ed; the
                      virtual address range is intentionally retained for the
                      process lifetime and only the ring handle is released. */
    struct rbipc_help_slot
        *help_slots; /**< Cooperative helper array for wait-free mode. */
    uint32_t
        help_slot_index; /**< Assigned index in cooperative helper array. */
    uint64_t handle_id;  /**< Process-unique monotonic handle ID for ABA-free
                            thread-local shadow ticket caching. */
};

/* Resolves the slot descriptor array with a cache-line alignment hint. The
 * hint is a no-op on compilers without __builtin_assume_aligned. */
#define RBIPC_SLOTS(ring)                                                      \
    ((rbipc_slot_t *)RBIPC_ASSUME_ALIGNED((ring)->slots, RBIPC_CACHE_LINE))

/**
 * @brief Bounded, null-terminating string copy without insecure C runtime
 * warnings.
 *
 * @details Copies characters from @p src to @p dest up to dest_size - 1 bytes
 * and guarantees NUL-termination. Defensively handles NULL pointers and
 * zero-length destination buffers.
 *
 * @param[out] dest      Destination character buffer.
 * @param[in]  dest_size Total byte capacity of destination buffer.
 * @param[in]  src       Source NUL-terminated string.
 */
RBIPC_INLINE void rbipc_str_copy(char *RBIPC_RESTRICT dest, size_t dest_size,
                                 const char *RBIPC_RESTRICT src) {
    if (RBIPC_UNLIKELY(!dest || dest_size == 0)) {
        return;
    }
    if (RBIPC_UNLIKELY(!src)) {
        dest[0] = '\0';
        return;
    }
    size_t i = 0;
    while (i + 1 < dest_size && src[i] != '\0') {
        dest[i] = src[i];
        i++;
    }
    dest[i] = '\0';
}

/* Single source of truth for all valid ring creation flags. */
#define RBIPC_KNOWN_CREATE_FLAGS                                               \
    (RBIPC_CREATE_OVERWRITE | RBIPC_ROLE_PRODUCER | RBIPC_ROLE_CONSUMER |      \
     RBIPC_ROLE_MONITOR | RBIPC_SHM_ANON | RBIPC_SHM_NAMED |                   \
     RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED | RBIPC_FLAG_HUGETLB |             \
     RBIPC_FLAG_WAIT_FREE | RBIPC_FLAG_ISOLATED | RBIPC_FLAG_CXL |             \
     RBIPC_FLAG_SOA | RBIPC_FLAG_CACHE_REMAP)

/**
 * @brief Map a monotonic logical ticket to its physical slot/SoA index.
 *
 * @details Identity modulo (@c ticket & mask) by default. When
 *          @ref RBIPC_FLAG_CACHE_REMAP is active and capacity spans at least
 *          two SoA cache lines, applies Nikolaev's bijective SCQ Cache_Remap
 *          permutation so consecutive tickets land on disjoint cache lines.
 */
RBIPC_NODISCARD RBIPC_INLINE uint32_t
rbipc_ring_slot_idx(const rbipc_ring_t *ring, uint64_t ticket) {
    uint32_t raw = (uint32_t)(ticket & (uint64_t)ring->cached_capacity_mask);
    if (RBIPC_UNLIKELY(ring->remap_shift_hi > 0U)) {
        return ((raw & ring->remap_line_mask) << ring->remap_shift_lo) |
               (raw >> ring->remap_shift_hi);
    }
    return raw;
}

/**
 * @brief Capacity-parameterized variant of @ref rbipc_hdr_slot_idx.
 *
 * @details Maps @p ticket to its physical slot/SoA index exactly like
 *          @ref rbipc_hdr_slot_idx, but masks with the caller-supplied
 *          capacity instead of re-reading the live shared
 *          @c hdr->capacity. Zero-Trust invariant: audit and statistics
 *          paths MUST index arrays sized by the attach-time validated
 *          cached capacity — never re-read the live header field for array
 *          indexing, because an attached peer can rewrite it (even with a
 *          recomputed CRC) to inflate the index space out of bounds.
 *
 * @param[in] hdr    Shared memory control header (flags read for CACHE_REMAP).
 * @param[in] cap    Validated slot capacity (attach-time cached value).
 * @param[in] ticket Monotonic logical ticket.
 * @return Physical slot index in [0, cap), or 0 if @p cap is 0 or not a
 *         power of two.
 */
RBIPC_NODISCARD RBIPC_INLINE uint32_t rbipc_hdr_slot_idx_cap(
    const rbipc_shm_header_t *hdr, uint32_t cap, uint64_t ticket) {
    if (RBIPC_UNLIKELY(cap == 0U || (cap & (cap - 1U)) != 0U)) {
        return 0U;
    }
    uint32_t raw = (uint32_t)(ticket & (uint64_t)(cap - 1U));
    if (RBIPC_UNLIKELY((le32toh(hdr->flags) & RBIPC_FLAG_CACHE_REMAP) != 0U)) {
        const uint32_t entries_per_line =
            (uint32_t)(RBIPC_CACHE_LINE / sizeof(uint64_t));
        if (cap >= (2U * entries_per_line)) {
            const uint32_t shift_lo = rbipc_ctz_32(entries_per_line);
            const uint32_t shift_hi = rbipc_ctz_32(cap) - shift_lo;
            const uint32_t line_mask = (1U << shift_hi) - 1U;
            return ((raw & line_mask) << shift_lo) | (raw >> shift_hi);
        }
    }
    return raw;
}

/**
 * @brief Header-only variant of @ref rbipc_ring_slot_idx for audit helpers
 *        that operate directly on @ref rbipc_shm_header_t.
 *
 * @details Delegates to @ref rbipc_hdr_slot_idx_cap using the live header
 *          capacity. Only safe for callers holding a freshly initialized
 *          local header (e.g. the create path); post-attach audit/stats
 *          paths must use @ref rbipc_hdr_slot_idx_cap with the validated
 *          cached capacity instead.
 */
RBIPC_NODISCARD RBIPC_INLINE uint32_t
rbipc_hdr_slot_idx(const rbipc_shm_header_t *hdr, uint64_t ticket) {
    return rbipc_hdr_slot_idx_cap(hdr, le32toh(hdr->capacity), ticket);
}

RBIPC_INLINE RBIPC_ATOMIC(uint64_t) *
    rbipc_ring_seq_ptr(const rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t idx) {
    return RBIPC_UNLIKELY(ring->is_soa && ring->is_trusted)
               ? &ring->soa_seqs[idx]
               : &ring->slots[idx].sequence;
}

/**
 * @brief Atomic read of the ring's wait policy (M-f): safe against concurrent
 *        rbipc_set_wait_policy stores from other threads.
 */
RBIPC_INLINE uint32_t
rbipc_ring_wait_policy(const rbipc_ring_t *RBIPC_RESTRICT ring) {
    return atomic_load_explicit(&ring->wait_policy, memory_order_relaxed);
}

RBIPC_INLINE RBIPC_ATOMIC(uint32_t) *
    rbipc_ring_len_ptr(const rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t idx) {
    return RBIPC_UNLIKELY(ring->is_soa && ring->is_trusted)
               ? &ring->soa_lens[idx]
               : &ring->slots[idx].len;
}

#endif /* RBIPC_INTERNAL_H */
