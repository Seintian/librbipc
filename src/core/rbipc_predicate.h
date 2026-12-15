/**
 * @file rbipc_predicate.h
 * @brief Domain predicates pattern: Pure, composable invariants and state
 * inspection
 *
 * Implements the Predicates Pattern to isolate state queries, invariant
 * contracts, and boundary conditions into pure, highly readable,
 * single-responsibility functions.
 */

#ifndef RBIPC_PREDICATE_H
#define RBIPC_PREDICATE_H

#include "rbipc.h"
#include "rbipc_attr.h"
#include "rbipc_math.h"
#include "rbipc_sync.h"
#include "rbipc_arch.h"

#include <stddef.h>
#include <stdint.h>
#include <limits.h>

/* ============================================================================
 * Pointer & Descriptor Validation Predicates
 * ============================================================================
 */

/**
 * @brief Evaluate whether a given memory pointer is non-null.
 *
 * @param[in] ptr Pointer address to inspect.
 * @return true if @p ptr is non-null, false otherwise.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_is_valid_ptr(const void *ptr) {
    return ptr != nullptr;
}

/**
 * @brief Evaluate whether a given memory pointer is null.
 *
 * @param[in] ptr Pointer address to inspect.
 * @return true if @p ptr is NULL, false otherwise.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_is_null(const void *ptr) {
    return ptr == nullptr;
}

/**
 * @brief Evaluate whether a file descriptor represents a non-negative open
 * descriptor.
 *
 * @param[in] fd File descriptor integer.
 * @return true if @p fd >= 0, false if negative.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_is_valid_fd(int fd) {
    return fd >= 0;
}

/**
 * @brief Evaluate whether a string is a valid POSIX shared memory name.
 *
 * @details Conforming to POSIX.1-2008 / shm_open(3), a portable shared memory
 * object identifier must begin with an initial forward slash ('/'), contain at
 * least one character following the slash, contain no additional slashes, and
 * not exceed NAME_MAX (255 characters). On Linux, these objects reside in the
 * RAM tmpfs filesystem mounted at /dev/shm, and are not filesystem paths on the
 * root filesystem (/).
 *
 * @param[in] name NUL-terminated shared memory name string.
 * @return true if valid, false otherwise.
 */
RBIPC_INLINE RBIPC_PURE bool rbipc_is_valid_shm_name(const char *name) {
    if (!name || name[0] != '/' || name[1] == '\0') {
        return false;
    }
    if (name[1] == '.' &&
        (name[2] == '\0' || (name[2] == '.' && name[3] == '\0'))) {
        return false;
    }
    size_t len = 0;
    while (name[++len] != '\0') {
        if (name[len] == '/') {
            return false;
        }
    }
    return len <= NAME_MAX;
}

/* ============================================================================
 * Arithmetic, Geometry, and Capacity Predicates
 * ============================================================================
 */

/**
 * @brief Evaluate whether an unsigned 32-bit integer is strictly a non-zero
 * power of two.
 *
 * @param[in] val Integer value to test.
 * @return true if @p val is a power of two, false otherwise.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_is_power_of_two(uint32_t val) {
    return rbipc_is_pow2_32(val);
}

/**
 * @brief Evaluate whether a ring buffer capacity satisfies architectural
 * constraints.
 *
 * @details Valid capacity must be a power of two, at least @ref
 * RBIPC_MIN_CAPACITY slots, and at most @ref RBIPC_MAX_CAPACITY slots.
 *
 * Microarchitectural Optimization:
 * Employs branchless unsigned range folding:
 * \f[
 *   (capacity - \text{MIN}) \le (\text{MAX} - \text{MIN})
 * \f]
 * Combined with the power-of-two invariant \f$capacity \ \& \ (capacity - 1) ==
 * 0\f$ via bitwise conjunction (`&`), this replaces three conditional branches
 * with single-cycle subtraction, comparison, and bitwise masking, eliminating
 * pipeline bubbles caused by branch predictor pressure.
 *
 * Reference:
 * - Henry S. Warren, Jr., "Hacker's Delight" (2nd ed., Addison-Wesley), §4.2
 * (Range Test).
 *
 * @param[in] capacity Slot capacity count to validate.
 * @return true if within admissible operational bounds, false otherwise.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_is_valid_capacity(size_t capacity) {
    return ((capacity - RBIPC_MIN_CAPACITY) <=
            (RBIPC_MAX_CAPACITY - RBIPC_MIN_CAPACITY)) &&
           ((capacity & (capacity - 1U)) == 0);
}

/**
 * @brief Evaluate whether a per-slot payload size is within valid limits.
 *
 * @param[in] slot_size Maximum payload capacity in bytes.
 * @return true if @p slot_size > 0 and does not risk integer overflow, false
 * otherwise.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_is_valid_slot_size(uint32_t slot_size) {
    return (slot_size > 0) && (slot_size <= RBIPC_MAX_SLOT_SIZE);
}

/**
 * @brief Evaluate whether system virtual memory page size is a valid
 * power-of-two.
 *
 * @param[in] page_size Memory page size in bytes (typically 4096).
 * @return true if non-zero power of two, false otherwise.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_is_valid_page_size(size_t page_size) {
    return (page_size > 0) && ((page_size & (page_size - 1)) == 0);
}

/* ============================================================================
 * Sequence Arithmetic Predicates
 * ============================================================================
 */

/**
 * @brief Evaluate whether two monotonic sequence numbers are equal under
 * modulo-2^64 arithmetic.
 *
 * @param[in] a Sequence number A.
 * @param[in] b Sequence number B.
 * @return true if sequence numbers are identical, false otherwise.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_seq_is_equal(uint64_t a, uint64_t b) {
    return rbipc_seq_diff(a, b) == 0;
}

/**
 * @brief Evaluate whether sequence number @p a is strictly ahead of sequence
 * number @p b.
 *
 * @param[in] a Sequence number A.
 * @param[in] b Sequence number B.
 * @return true if @p a is ahead of @p b, false otherwise.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_seq_is_ahead(uint64_t a, uint64_t b) {
    return rbipc_seq_diff(a, b) > 0;
}

/**
 * @brief Evaluate whether sequence number @p a is strictly behind sequence
 * number @p b.
 *
 * @param[in] a Sequence number A.
 * @param[in] b Sequence number B.
 * @return true if @p a is behind @p b, false otherwise.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_seq_is_behind(uint64_t a, uint64_t b) {
    return rbipc_seq_diff(a, b) < 0;
}

/* ============================================================================
 * Slot State Machine Predicates
 * ============================================================================
 */

/**
 * @brief Evaluate whether a slot descriptor sequence matches vacant state for
 * ticket @p ticket.
 *
 * @param[in] seq    Current sequence word loaded from slot descriptor.
 * @param[in] ticket Reserving producer ticket number.
 * @return true if slot is ready for producer reservation, false otherwise.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_slot_is_vacant(uint64_t seq,
                                                   uint64_t ticket) {
    return rbipc_seq_diff(seq, ticket) == 0;
}

/**
 * @brief Evaluate whether a slot descriptor sequence matches ready state for
 * ticket @p ticket.
 *
 * @param[in] seq    Current sequence word loaded from slot descriptor.
 * @param[in] ticket Acquiring consumer ticket number.
 * @return true if slot payload has been committed by producer, false otherwise.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_slot_is_ready(uint64_t seq,
                                                  uint64_t ticket) {
    return rbipc_seq_diff(seq, ticket + 1) == 0;
}

/**
 * @brief Extract the sequence turn from a slot word across descriptor layouts.
 *
 * @details In packed mode the 48-bit turn occupies the high bits of the
 * descriptor word; otherwise the word is the plain sequence. Employs branchless
 * arithmetic shift selection: because @ref RBIPC_PACKED_SEQ_SHIFT is a power of
 * two (16), the compiler lowers `(unsigned)is_packed * RBIPC_PACKED_SEQ_SHIFT`
 * to a single shift, avoiding conditional branches on high-frequency polling
 * paths.
 *
 * @param[in] word      Current sequence/descriptor word loaded from slot.
 * @param[in] is_packed True if ring operates in packed 64-bit descriptor mode.
 * @return The sequence turn value.
 */
RBIPC_INLINE RBIPC_CONST uint64_t rbipc_slot_seq_from_word(uint64_t word,
                                                           bool is_packed) {
    return word >> ((unsigned int)is_packed * RBIPC_PACKED_SEQ_SHIFT);
}

/**
 * @brief Mask a ticket to the stored turn width across descriptor layouts.
 *
 * @details In packed mode the stored turn occupies only the low 48 bits, so the
 * comparing ticket is masked to 48 bits. Without this mask, once tickets exceed
 * 2^48 the wrapped stored turn can never match the full ticket and the ring
 * deadlocks.
 *
 * @param[in] ticket    Ticket number to compare.
 * @param[in] is_packed True if ring operates in packed 64-bit descriptor mode.
 * @return The ticket masked to the stored turn width.
 */
RBIPC_INLINE RBIPC_CONST uint64_t rbipc_slot_ticket_masked(uint64_t ticket,
                                                           bool is_packed) {
    return is_packed ? (ticket & RBIPC_PACKED_SEQ_TURN_MASK) : ticket;
}

/**
 * @brief Evaluate whether a slot descriptor sequence matches vacant state
 * across descriptor layouts.
 *
 * @param[in] word      Current sequence/descriptor word loaded from slot.
 * @param[in] ticket    Reserving producer ticket number.
 * @param[in] is_packed True if ring operates in packed 64-bit descriptor mode;
 * false otherwise.
 * @return true if slot sequence equals ticket under modulo arithmetic, false
 * otherwise.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_slot_is_vacant_any(uint64_t word,
                                                       uint64_t ticket,
                                                       bool is_packed) {
    return rbipc_seq_diff(rbipc_slot_seq_from_word(word, is_packed),
                          rbipc_slot_ticket_masked(ticket, is_packed)) == 0;
}

/**
 * @brief Evaluate whether a slot descriptor sequence matches ready state across
 * descriptor layouts.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_slot_is_ready_any(uint64_t word,
                                                      uint64_t ticket,
                                                      bool is_packed) {
    return rbipc_seq_diff(rbipc_slot_seq_from_word(word, is_packed),
                          rbipc_slot_ticket_masked(ticket + 1, is_packed)) == 0;
}

/**
 * @brief Evaluate whether sequence in word is strictly behind target across
 * descriptor layouts.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_seq_is_behind_any(uint64_t word,
                                                      uint64_t target,
                                                      bool is_packed) {
    uint64_t diff = rbipc_slot_seq_from_word(word, is_packed) -
                    rbipc_slot_ticket_masked(target, is_packed);
    return is_packed ? ((int64_t)(diff << RBIPC_PACKED_SEQ_SHIFT) < 0)
                     : ((int64_t)diff < 0);
}

/**
 * @brief Evaluate whether slot state word equals RBIPC_SLOT_EMPTY.
 *
 * @param[in] state Slot state word.
 * @return true if empty, false otherwise.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_slot_state_is_empty(uint32_t state) {
    return state == RBIPC_SLOT_EMPTY;
}

/**
 * @brief Evaluate whether slot state word equals RBIPC_SLOT_RESERVING.
 *
 * @param[in] state Slot state word.
 * @return true if reserving, false otherwise.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_slot_state_is_reserving(uint32_t state) {
    return state == RBIPC_SLOT_RESERVING;
}

/**
 * @brief Evaluate whether slot state word equals RBIPC_SLOT_RESERVED.
 *
 * @param[in] state Slot state word.
 * @return true if reserved, false otherwise.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_slot_state_is_reserved(uint32_t state) {
    return state == RBIPC_SLOT_RESERVED;
}

/**
 * @brief Evaluate whether slot state word equals RBIPC_SLOT_COMMITTED.
 *
 * @param[in] state Slot state word.
 * @return true if committed, false otherwise.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_slot_state_is_committed(uint32_t state) {
    return state == RBIPC_SLOT_COMMITTED;
}

/**
 * @brief Evaluate whether slot state word equals RBIPC_SLOT_POISONED.
 *
 * @param[in] state Slot state word.
 * @return true if poisoned, false otherwise.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_slot_state_is_poisoned(uint32_t state) {
    return state == RBIPC_SLOT_POISONED;
}

/* ============================================================================
 * Header & Ring Invariant Predicates
 * ============================================================================
 */

/**
 * @brief Computes the hardware-accelerated CRC32C of immutable layout geometry
 * fields bound to a specific compile-time cache-line ABI size.
 *
 * @details Folding the canonical little-endian @p cache_line_bytes into the
 * header checksum guarantees that @ref rbipc_attach rejects any producer /
 * consumer compiled with a mismatched `-DRBIPC_CACHE_LINE` — even for small
 * rings whose control regions round up to the same page-aligned `data_offset`.
 *
 * @param[in] hdr              Shared memory control header.
 * @param[in] cache_line_bytes Compile-time `RBIPC_CACHE_LINE` geometry in
 *                             bytes.
 * @return 32-bit CRC32C checksum.
 */
RBIPC_INLINE uint32_t rbipc_header_calc_crc_for_geometry(
    const rbipc_shm_header_t *hdr, uint32_t cache_line_bytes) {
    const uint8_t *start =
        ((const uint8_t *)hdr) + offsetof(rbipc_shm_header_t, version);
    size_t len = offsetof(rbipc_shm_header_t, header_crc) -
                 offsetof(rbipc_shm_header_t, version);
    uint32_t cl_le = htole32(cache_line_bytes);
    uint32_t crc = rbipc_crc32c_update(0xFFFFFFFFU, start, len);
    crc = rbipc_crc32c_update(crc, &cl_le, sizeof(cl_le));
    return ~crc;
}

/**
 * @brief Computes the hardware-accelerated CRC32C of immutable layout geometry
 * fields for the active compile-time @ref RBIPC_CACHE_LINE ABI.
 *
 * @param[in] hdr Shared memory control header.
 * @return 32-bit CRC32C checksum.
 */
RBIPC_INLINE uint32_t rbipc_header_calc_crc(const rbipc_shm_header_t *hdr) {
    return rbipc_header_calc_crc_for_geometry(hdr, (uint32_t)RBIPC_CACHE_LINE);
}

/**
 * @brief Validate all structural control header invariants, CRC32C checksum,
 * and geometric parameters.
 *
 * @param[in] hdr Shared memory control header.
 * @return true if header matches magic signature, version, CRC32C, and
 * power-of-two constraints; false otherwise.
 */
RBIPC_INLINE bool rbipc_header_is_valid(const rbipc_shm_header_t *hdr) {
    if (!hdr)
        return false;
    uint64_t magic = atomic_load_explicit(&hdr->magic, memory_order_acquire);
    if (le64toh(magic) != RBIPC_MAGIC)
        return false;
    if (le32toh(hdr->version) != RBIPC_VERSION)
        return false;
    if (le32toh(hdr->header_crc) != rbipc_header_calc_crc(hdr))
        return false;
    uint32_t flags = le32toh(hdr->flags);
    const uint32_t valid_hdr_flags = RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED |
                                     RBIPC_FLAG_HUGETLB | RBIPC_FLAG_WAIT_FREE |
                                     RBIPC_FLAG_ISOLATED | RBIPC_FLAG_CXL |
                                     RBIPC_FLAG_SOA | RBIPC_FLAG_CACHE_REMAP;
    if ((flags & ~valid_hdr_flags) != 0U)
        return false;
    uint32_t cap = le32toh(hdr->capacity);
    if (!rbipc_is_valid_capacity(cap))
        return false;
    if (le32toh(hdr->capacity_mask) != (cap - 1U))
        return false;
    uint32_t slot_sz = le32toh(hdr->slot_size);
    if (!rbipc_is_valid_slot_size(slot_sz) || le64toh(hdr->data_size) == 0)
        return false;
    if (((flags & RBIPC_FLAG_PACKED) != 0U) && slot_sz > RBIPC_PACKED_MAX_LEN)
        return false;
    uint64_t data_offset = le64toh(hdr->data_offset);
    if (data_offset == 0 || le64toh(hdr->total_shm_size) <= data_offset)
        return false;
    return true;
}

/**
 * @brief Evaluate whether the ring buffer has entered cooperative shutdown
 * state.
 *
 * @param[in] hdr Shared memory control header.
 * @return true if shutdown flag is set, false otherwise.
 */
RBIPC_INLINE bool rbipc_ring_is_shutdown(const rbipc_shm_header_t *hdr) {
    if (RBIPC_UNLIKELY(!hdr))
        return true;
    return atomic_load_explicit(&hdr->shutdown_flag, memory_order_relaxed) != 0;
}

/**
 * @brief Evaluate whether the ring buffer is shut down and all committed data
 * has been drained.
 *
 * @param[in] hdr         Shared memory control header.
 * @param[in] read_ticket Current reader ticket being processed.
 * @return true if shutdown is signaled and all published messages are consumed,
 * false otherwise.
 */
RBIPC_INLINE bool rbipc_ring_is_drained_on_shutdown(
    const rbipc_shm_header_t *hdr, uint64_t read_ticket) {
    if (RBIPC_UNLIKELY(!hdr)) {
        return true;
    }
    if (RBIPC_UNLIKELY(atomic_load_explicit(&hdr->shutdown_flag,
                                            memory_order_acquire) != 0)) {
        uint64_t cur_write =
            atomic_load_explicit(&hdr->write_ticket, memory_order_acquire);
        return rbipc_seq_diff(read_ticket, cur_write) >= 0;
    }
    return false;
}

/* ============================================================================
 * Synchronization & Waiter Predicates
 * ============================================================================
 */

/**
 * @brief Evaluate whether a synchronization state has an active deadline.
 *
 * @param[in] state Pointer to sync state.
 * @return true if deadline is configured, false otherwise.
 */
RBIPC_INLINE RBIPC_PURE bool rbipc_sync_has_deadline(
    const rbipc_sync_state_t *state) {
    return state != nullptr && state->has_deadline;
}

/**
 * @brief Evaluate whether the synchronization state deadline has expired
 * relative to current time.
 *
 * @param[in] state  Pointer to sync state.
 * @param[in] now_ns Current monotonic timestamp in nanoseconds.
 * @return true if expired, false otherwise.
 */
RBIPC_INLINE RBIPC_PURE bool rbipc_sync_is_expired(
    const rbipc_sync_state_t *state, uint64_t now_ns) {
    if (!state || !state->has_deadline)
        return false;
    return now_ns >= state->deadline_ns;
}

/**
 * @brief Evaluate whether any threads are actively suspended waiting on a futex
 * word.
 *
 * @param[in] waiters Atomic counter of active futex waiters.
 * @return true if waiter count > 0, false otherwise.
 */
RBIPC_INLINE bool rbipc_sync_has_waiters(const RBIPC_ATOMIC(uint32_t) *
                                         waiters) {
    return waiters != nullptr &&
           atomic_load_explicit(waiters, memory_order_acquire) > 0;
}

/**
 * @brief Determine whether a futex wakeup kernel syscall should be dispatched.
 *
 * @param[in] waiters Atomic counter of active futex waiters (may be NULL).
 * @return true if @p waiters is NULL (defensive fallback) or waiter count > 0;
 * false if 0 waiters.
 */
RBIPC_INLINE bool rbipc_sync_should_wake(const RBIPC_ATOMIC(uint32_t) *
                                         waiters) {
    return !waiters || atomic_load_explicit(waiters, memory_order_acquire) > 0;
}

#endif /* RBIPC_PREDICATE_H */
