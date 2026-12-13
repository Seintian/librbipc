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
#include "rbipc_attr.h"
#include "rbipc_predicate.h"

#include <limits.h>
#include <stdbool.h>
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
    uint32_t wait_policy;      /**< Wait and backoff synchronization policy
                                  (RBIPC_WAIT_ADAPTIVE (default),
                                  RBIPC_WAIT_ZERO_SPIN, or RBIPC_WAIT_HW_MONITOR). */
    int event_fd; /**< Bound eventfd descriptor for epoll reactor integration
                     (-1 if disabled). */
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
    bool is_soa; /**< True if ring uses ABI v2 SoA contiguous sequence array. */
    _Atomic uint64_t *soa_seqs; /**< Contiguous 8B sequence array (when
                                   is_soa). */
    _Atomic uint32_t *soa_lens; /**< Contiguous 4B length array (when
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
    _Atomic uint64_t cached_read_ticket;  /**< FastForward shadow bound for
                                             producer write-space checks. */
    _Atomic uint64_t cached_write_ticket; /**< FastForward shadow bound for
                                             consumer data-ready checks. */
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
     RBIPC_FLAG_SOA)

/**
 * @brief Compute the cache-line-aligned SoA sequence and length array pointers
 *        within the shared memory control region.
 */
RBIPC_INLINE void rbipc_calc_soa_ptrs(rbipc_slot_t *slots, uint32_t capacity,
                                      size_t help_bytes,
                                      _Atomic uint64_t **out_seqs,
                                      _Atomic uint32_t **out_lens) {
    size_t soa_off = ((size_t)capacity * sizeof(rbipc_slot_t)) + help_bytes;
    size_t seq_bytes =
        (((size_t)capacity * sizeof(uint64_t)) + (RBIPC_CACHE_LINE - 1U)) &
        ~((size_t)RBIPC_CACHE_LINE - 1U);
    _Atomic uint64_t *seqs = (_Atomic uint64_t *)((char *)slots + soa_off);
    *out_seqs = seqs;
    *out_lens = (_Atomic uint32_t *)((char *)seqs + seq_bytes);
}

RBIPC_INLINE _Atomic uint64_t *rbipc_ring_seq_ptr(
    const rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t idx) {
    return RBIPC_UNLIKELY(ring->is_soa && ring->is_trusted)
               ? &ring->soa_seqs[idx]
               : &ring->slots[idx].sequence;
}

RBIPC_INLINE _Atomic uint32_t *rbipc_ring_len_ptr(
    const rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t idx) {
    return RBIPC_UNLIKELY(ring->is_soa && ring->is_trusted)
               ? &ring->soa_lens[idx]
               : &ring->slots[idx].len;
}

/**
 * @brief Evaluate whether an allocated ring handle satisfies all operational
 * invariants.
 *
 * @param[in] ring Pointer to ring handle to validate.
 * @return true if non-null, all memory regions are mapped, and header matches
 * protocol invariants; false otherwise.
 */
RBIPC_INLINE RBIPC_PURE bool rbipc_ring_is_valid(const rbipc_ring_t *ring) {
    if (RBIPC_UNLIKELY(!ring))
        return false;
    if (RBIPC_UNLIKELY(!ring->hdr || !ring->slots || !ring->ctrl_map ||
                       !ring->data_map))
        return false;
    return rbipc_header_is_valid(ring->hdr);
}

#endif /* RBIPC_INTERNAL_H */
