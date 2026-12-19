/**
 * @file rbipc_slot.c
 * @brief Implementation of slot state transitions, sequence management, and
 * crash detection.
 *
 * @details Implements atomic memory ordering synchronization for slot
 * transitions, sequence progression under modular ring turns, and delegates
 * process auditing to rbipc_audit.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc_slot.h"
#include "rbipc_attr.h"
#include "rbipc_audit.h"
#include "rbipc_predicate.h"

/**
 * @brief Initialize the common slot control fields (everything but sequence).
 * @details Shared by single-slot init and the packed table-init branch; the
 *          sequence word is set separately since packed mode packs the ticket
 *          and state into it.
 */
RBIPC_INLINE void rbipc_slot_init_fields(rbipc_slot_t *slot) {
    atomic_init(&slot->state, RBIPC_SLOT_EMPTY);
    atomic_init(&slot->producer_pid, 0);
    atomic_init(&slot->len, 0);
    atomic_init(&slot->consumer_pid, 0);
    atomic_init(&slot->acquire_timestamp_ns, 0);
}

/**
 * @brief Initialize an individual slot control descriptor in shared memory.
 *
 * @param[out] slot  Direct pointer to slot descriptor.
 * @param[in]  index Linear index corresponding to initial sequence position.
 */
RBIPC_INLINE void rbipc_slot_init_single(rbipc_slot_t *slot, uint32_t index) {
    atomic_init(&slot->sequence, index);
    rbipc_slot_init_fields(slot);
}

/**
 * @brief Initialize all slot control descriptors in shared memory.
 *
 * @details Microarchitectural Optimization: Loop Unswitching (Invariant
 * Hoisting). The descriptor layout boolean @p is_packed is structurally
 * invariant across the entire ring buffer. Evaluating `if (is_packed)` inside
 * the loop creates @p capacity redundant branch evaluations and prevents SIMD
 * auto-vectorization. Hoisting the invariant branch outside produces two
 * specialized, branchless loops that can be unrolled and vectorized by the
 * compiler backend.
 *
 * @param[out] slots     Direct pointer to slot descriptor table.
 * @param[in]  capacity  Total number of slots in the ring buffer.
 * @param[in]  is_packed True if ring operates in packed 64-bit descriptor mode;
 * false otherwise.
 */
RBIPC_LEAF
void rbipc_slot_init_table_ex(rbipc_slot_t *RBIPC_RESTRICT slots,
                              uint32_t capacity, bool is_packed) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slots)))
        return;
    rbipc_slot_t *s =
        (rbipc_slot_t *)RBIPC_ASSUME_ALIGNED(slots, RBIPC_CACHE_LINE);
    if (is_packed) {
        for (uint32_t i = 0; i < capacity; ++i) {
            atomic_init(&s[i].sequence,
                        rbipc_slot_pack(i, 0, RBIPC_SLOT_EMPTY));
            rbipc_slot_init_fields(&s[i]);
        }
    } else {
        for (uint32_t i = 0; i < capacity; ++i) {
            rbipc_slot_init_single(&s[i], i);
        }
    }
}

RBIPC_LEAF
void rbipc_slot_init_table(rbipc_slot_t *RBIPC_RESTRICT slots,
                           uint32_t capacity) {
    rbipc_slot_init_table_ex(slots, capacity, false);
}

RBIPC_LEAF
void rbipc_slot_commit_packed(rbipc_slot_t *slot, uint64_t ticket,
                              uint32_t len) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slot)))
        return;
    /* In packed mode the slot state is encoded in the packed sequence word, so
     * there is no separate state store: the reader decodes it via
     * rbipc_slot_unpack_state(). Writing slot->state here would be a redundant
     * cache-line store on the hot path. */
    uint64_t packed = rbipc_slot_pack(ticket + 1, len, RBIPC_SLOT_COMMITTED);
    atomic_store_explicit(&slot->sequence, packed, memory_order_release);
}

RBIPC_LEAF
bool rbipc_slot_poison_packed(rbipc_slot_t *slot, uint64_t ticket) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slot)))
        return false;
    uint64_t t = ticket & RBIPC_PACKED_SEQ_TURN_MASK;
    uint64_t cur = atomic_load_explicit(&slot->sequence, memory_order_acquire);
    while (true) {
        uint64_t seq = rbipc_slot_unpack_seq(cur);
        if (seq != t) {
            return false;
        }
        uint64_t poisoned = rbipc_slot_pack(t + 1, 0, RBIPC_SLOT_POISONED);
        if (atomic_compare_exchange_weak_explicit(
                &slot->sequence, &cur, poisoned, memory_order_release,
                memory_order_acquire)) {
            return true;
        }
    }
}

RBIPC_LEAF
bool rbipc_slot_release_packed(rbipc_slot_t *slot, uint64_t ticket,
                               uint32_t capacity) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slot)))
        return false;
    /* Clear all Tier-1 ownership fields before publishing vacancy. The
     * "unused fields" rationale is false: the audit engine re-reads
     * slot->state / slot->producer_pid (heal fallback, dead-producer
     * recovery) and slot->consumer_pid / acquire_timestamp_ns (lease
     * revocation) on recycled turns. Stale state=RESERVED plus a stale dead
     * producer_pid makes rbipc_audit_recover_dead_producer_ex falsely poison
     * the NEXT turn (which has no grace period), and stale consumer fields
     * expose mid-write slots to lease revocation. The release store on
     * sequence orders the clears before vacancy becomes visible. */
    atomic_store_explicit(&slot->state, RBIPC_SLOT_EMPTY, memory_order_relaxed);
    atomic_store_explicit(&slot->producer_pid, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->consumer_pid, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->acquire_timestamp_ns, 0, memory_order_relaxed);
    uint64_t next_packed =
        rbipc_slot_pack(ticket + (uint64_t)capacity, 0, RBIPC_SLOT_EMPTY);
    atomic_store_explicit(&slot->sequence, next_packed, memory_order_release);
    return true;
}

RBIPC_LEAF
void rbipc_slot_mark_reserving(rbipc_slot_t *slot, pid_t pid) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slot)))
        return;
    atomic_store_explicit(&slot->producer_pid, (uint32_t)pid,
                          memory_order_relaxed);
    atomic_store_explicit(&slot->state, RBIPC_SLOT_RESERVING,
                          memory_order_release);
}

RBIPC_LEAF
void rbipc_slot_mark_reserved(rbipc_slot_t *slot, pid_t pid) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slot)))
        return;
    atomic_store_explicit(&slot->producer_pid, (uint32_t)pid,
                          memory_order_relaxed);
    atomic_store_explicit(&slot->state, RBIPC_SLOT_RESERVED,
                          memory_order_release);
}

RBIPC_LEAF
void rbipc_slot_commit(rbipc_slot_t *slot, uint64_t ticket, uint32_t len) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slot)))
        return;
    atomic_store_explicit(&slot->len, len, memory_order_relaxed);
    atomic_store_explicit(&slot->state, RBIPC_SLOT_COMMITTED,
                          memory_order_relaxed);
    atomic_store_explicit(&slot->sequence, ticket + 1, memory_order_release);
}

RBIPC_LEAF
bool rbipc_slot_poison(rbipc_slot_t *slot, uint64_t ticket) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slot)))
        return false;
    uint64_t seq = atomic_load_explicit(&slot->sequence, memory_order_acquire);
    if (seq != ticket) {
        return false;
    }
    uint32_t state = atomic_load_explicit(&slot->state, memory_order_acquire);
    while (state == RBIPC_SLOT_RESERVED || state == RBIPC_SLOT_RESERVING ||
           state == RBIPC_SLOT_EMPTY) {
        if (atomic_load_explicit(&slot->sequence, memory_order_acquire) !=
            ticket) {
            return false;
        }
        uint32_t orig_state = state;
        if (atomic_compare_exchange_weak_explicit(
                &slot->state, &state, RBIPC_SLOT_POISONED, memory_order_release,
                memory_order_relaxed)) {
            uint64_t expected_seq = ticket;
            if (atomic_compare_exchange_strong_explicit(
                    &slot->sequence, &expected_seq, ticket + 1,
                    memory_order_release, memory_order_relaxed)) {
                return true;
            }
            /* Sequence advanced concurrently; revert POISONED so a recycled
             * turn is never left corrupted. */
            uint32_t poisoned_state = RBIPC_SLOT_POISONED;
            (void)atomic_compare_exchange_strong_explicit(
                &slot->state, &poisoned_state, orig_state, memory_order_release,
                memory_order_relaxed);
            return false;
        }
    }
    return false;
}

RBIPC_LEAF
void rbipc_slot_mark_acquired(rbipc_slot_t *slot, pid_t pid,
                              uint64_t timestamp_ns) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slot)))
        return;
    atomic_store_explicit(&slot->consumer_pid, (uint32_t)pid,
                          memory_order_relaxed);
    atomic_store_explicit(&slot->acquire_timestamp_ns, timestamp_ns,
                          memory_order_relaxed);
}

/**
 * @brief Reset a recovered slot back to the vacant EMPTY state.
 *
 * @details Clears producer/consumer ownership and length, marks the slot EMPTY,
 * and advances its sequence to @p next_seq so the slot becomes claimable again.
 * Caller must have already cleared @c consumer_pid via a successful CAS.
 *
 * @param[in,out] slot         Slot descriptor to reset.
 * @param[in]     expected_seq Expected sequence word for CAS validation.
 * @param[in]     next_seq     Sequence value to publish (packed or plain).
 */
RBIPC_INLINE bool rbipc_slot_reset_to_vacant_cas(rbipc_slot_t *slot,
                                                 uint64_t expected_seq,
                                                 uint64_t next_seq) {
    atomic_store_explicit(&slot->producer_pid, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->acquire_timestamp_ns, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->len, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->state, RBIPC_SLOT_EMPTY, memory_order_release);
    return atomic_compare_exchange_strong_explicit(
        &slot->sequence, &expected_seq, next_seq, memory_order_release,
        memory_order_relaxed);
}

RBIPC_LEAF
bool rbipc_slot_recover_dead_consumer_ex(rbipc_slot_t *slot, uint64_t ticket,
                                         bool is_packed) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slot)))
        return false;
    uint64_t seq_before =
        atomic_load_explicit(&slot->sequence, memory_order_acquire);
    if (rbipc_slot_is_vacant_any(seq_before, ticket, is_packed)) {
        return false;
    }
    uint32_t cpid =
        atomic_load_explicit(&slot->consumer_pid, memory_order_relaxed);
    if (cpid > 0 && !rbipc_audit_is_peer_alive((pid_t)cpid)) {
        if (atomic_load_explicit(&slot->sequence, memory_order_acquire) !=
            seq_before) {
            return false;
        }
        if (!atomic_compare_exchange_strong_explicit(&slot->consumer_pid, &cpid,
                                                     0, memory_order_acq_rel,
                                                     memory_order_relaxed)) {
            return false;
        }
        /* Re-verify sequence after claiming consumer_pid so a recycled turn
         * owned by the same PID is never clobbered. */
        if (atomic_load_explicit(&slot->sequence, memory_order_acquire) !=
            seq_before) {
            uint32_t zero_pid = 0;
            (void)atomic_compare_exchange_strong_explicit(
                &slot->consumer_pid, &zero_pid, cpid, memory_order_release,
                memory_order_relaxed);
            return false;
        }
        uint64_t next_seq =
            is_packed ? rbipc_slot_pack(ticket, 0, RBIPC_SLOT_EMPTY) : ticket;
        return rbipc_slot_reset_to_vacant_cas(slot, seq_before, next_seq);
    }
    return false;
}

RBIPC_LEAF
bool rbipc_slot_recover_expired_lease_ex(rbipc_slot_t *slot,
                                         uint64_t target_vacant_ticket,
                                         uint64_t lease_timeout_ns,
                                         uint64_t now_ns, bool is_packed) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slot) || lease_timeout_ns == 0))
        return false;
    uint64_t seq_before =
        atomic_load_explicit(&slot->sequence, memory_order_acquire);
    if (rbipc_slot_is_vacant_any(seq_before, target_vacant_ticket, is_packed)) {
        return false;
    }
    uint32_t cpid =
        atomic_load_explicit(&slot->consumer_pid, memory_order_relaxed);
    if (cpid > 0) {
        uint64_t acquired_ts = atomic_load_explicit(&slot->acquire_timestamp_ns,
                                                    memory_order_relaxed);
        if (acquired_ts > 0 && now_ns > acquired_ts &&
            (now_ns - acquired_ts) >= lease_timeout_ns) {
            if (atomic_load_explicit(&slot->sequence, memory_order_acquire) !=
                seq_before) {
                return false;
            }
            if (!atomic_compare_exchange_strong_explicit(
                    &slot->consumer_pid, &cpid, 0, memory_order_acq_rel,
                    memory_order_relaxed)) {
                return false;
            }
            /* Re-verify sequence after claiming consumer_pid so a recycled turn
             * owned by the same PID is never clobbered. */
            if (atomic_load_explicit(&slot->sequence, memory_order_acquire) !=
                seq_before) {
                uint32_t zero_pid = 0;
                (void)atomic_compare_exchange_strong_explicit(
                    &slot->consumer_pid, &zero_pid, cpid, memory_order_release,
                    memory_order_relaxed);
                return false;
            }
            uint64_t next_seq =
                is_packed
                    ? rbipc_slot_pack(target_vacant_ticket, 0, RBIPC_SLOT_EMPTY)
                    : target_vacant_ticket;
            return rbipc_slot_reset_to_vacant_cas(slot, seq_before, next_seq);
        }
    }
    return false;
}

RBIPC_LEAF
bool rbipc_slot_release_ex(rbipc_slot_t *slot, uint64_t ticket,
                           uint32_t capacity, pid_t expected_pid) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slot)))
        return false;
    uint32_t cpid = (uint32_t)expected_pid;
    if (cpid > 0) {
        uint32_t current_cpid = cpid;
        if (!atomic_compare_exchange_strong_explicit(
                &slot->consumer_pid, &current_cpid, 0, memory_order_acq_rel,
                memory_order_relaxed)) {
            return false;
        }
    } else {
        atomic_store_explicit(&slot->consumer_pid, 0, memory_order_relaxed);
    }
    atomic_store_explicit(&slot->producer_pid, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->acquire_timestamp_ns, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->state, RBIPC_SLOT_EMPTY, memory_order_release);
    atomic_store_explicit(&slot->sequence, ticket + capacity,
                          memory_order_release);
    return true;
}
