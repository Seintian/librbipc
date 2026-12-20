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
bool rbipc_slot_commit_packed(rbipc_slot_t *slot, uint64_t ticket,
                              uint32_t len) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slot)))
        return false;
    /* In packed mode the slot state is encoded in the packed sequence word, so
     * there is no separate state store: the reader decodes it via
     * rbipc_slot_unpack_state(). Writing slot->state here would be a redundant
     * cache-line store on the hot path.
     *
     * The sequence-word CAS is the commit linearization point: the packed
     * poisoner (rbipc_slot_poison_packed) CASes the same word from
     * pack(ticket, 0, EMPTY), so whoever wins owns the turn. The expected
     * pre-commit word is deterministic pack(ticket, 0, EMPTY): the previous
     * release normalized the len bits to 0 (rbipc_slot_release_packed), and
     * the mark CAS (rbipc_slot_mark_reserved) already arbitrated the Tier-1
     * state field against non-packed poisoners. On CAS failure the sequence
     * was already advanced to ticket + 1 by the poisoner and consumers skip
     * the turn; the caller must abort instead of publishing over the poison
     * (a blind store here would corrupt a recycled slot with a backward
     * sequence after the consumer skipped the turn). */
    uint64_t expected = rbipc_slot_pack(ticket, 0, RBIPC_SLOT_EMPTY);
    uint64_t committed = rbipc_slot_pack(ticket + 1, len, RBIPC_SLOT_COMMITTED);
    return atomic_compare_exchange_strong_explicit(
        &slot->sequence, &expected, committed, memory_order_release,
        memory_order_acquire);
}

RBIPC_LEAF
bool rbipc_slot_poison_packed(rbipc_slot_t *slot, uint64_t ticket) {
    return rbipc_slot_poison_packed_ex(slot, ticket, false);
}

RBIPC_LEAF
bool rbipc_slot_poison_packed_ex(rbipc_slot_t *slot, uint64_t ticket,
                                 bool unclaimed_only) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slot)))
        return false;
    uint64_t t = ticket & RBIPC_PACKED_SEQ_TURN_MASK;
    if (unclaimed_only) {
        /* Arbitrate the claim on the Tier-1 state field (the same domain as
         * rbipc_slot_mark_reserved): a marked-but-uncommitted packed turn
         * still reads pack(t, 0, EMPTY) in the packed word, so the word
         * alone cannot distinguish claimed from unclaimed and a word-only
         * CAS would steal a live producer's turn between the healer's
         * unclaimed snapshot and the poison. */
        uint32_t expected_state = RBIPC_SLOT_EMPTY;
        if (!atomic_compare_exchange_strong_explicit(
                &slot->state, &expected_state, RBIPC_SLOT_POISONED,
                memory_order_acquire, memory_order_relaxed)) {
            return false;
        }
        uint64_t expected = rbipc_slot_pack(t, 0, RBIPC_SLOT_EMPTY);
        if (atomic_compare_exchange_strong_explicit(
                &slot->sequence, &expected,
                rbipc_slot_pack(t + 1, 0, RBIPC_SLOT_POISONED),
                memory_order_release, memory_order_acquire)) {
            return true;
        }
        /* A packed producer won the word CAS concurrently (the packed commit
         * arbitrates on the word and does not consult the Tier-1 state
         * field): the producer owns the turn, restore the state field so the
         * next audit fallback read is not misled. */
        uint32_t poisoned_state = RBIPC_SLOT_POISONED;
        (void)atomic_compare_exchange_strong_explicit(
            &slot->state, &poisoned_state, RBIPC_SLOT_EMPTY,
            memory_order_release, memory_order_relaxed);
        return false;
    }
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
    /* Release-side ownership proof (BUG-6): the packed word must still carry
     * the committed turn ticket + 1 (any state/len bits — a poisoned turn is
     * released by the consumer's skip path exactly like a committed one). A
     * stale or double release fails closed instead of blindly storing a
     * backward sequence into a recycled turn. */
    uint64_t cur = atomic_load_explicit(&slot->sequence, memory_order_acquire);
    if (rbipc_slot_unpack_seq(cur) !=
        ((ticket + 1ULL) & RBIPC_PACKED_SEQ_TURN_MASK)) {
        return false;
    }
    /* Clear all Tier-1 ownership fields before publishing vacancy. The
     * "unused fields" rationale is false: the audit engine re-reads
     * slot->state / slot->producer_pid (heal fallback, dead-producer
     * recovery) and slot->consumer_pid / acquire_timestamp_ns (lease
     * revocation) on recycled turns. Stale state=RESERVED plus a stale dead
     * producer_pid makes rbipc_audit_recover_dead_producer_ex falsely poison
     * the NEXT turn (which has no grace period), and stale consumer fields
     * expose mid-write slots to lease revocation. The CAS release store on
     * sequence orders the clears before vacancy becomes visible. */
    atomic_store_explicit(&slot->state, RBIPC_SLOT_EMPTY, memory_order_relaxed);
    atomic_store_explicit(&slot->producer_pid, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->consumer_pid, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->acquire_timestamp_ns, 0, memory_order_relaxed);
    uint64_t next_packed =
        rbipc_slot_pack(ticket + (uint64_t)capacity, 0, RBIPC_SLOT_EMPTY);
    if (!atomic_compare_exchange_strong_explicit(
            &slot->sequence, &cur, next_packed, memory_order_release,
            memory_order_acquire)) {
        return false;
    }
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
bool rbipc_slot_mark_reserved(rbipc_slot_t *slot, pid_t pid) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slot)))
        return false;
    atomic_store_explicit(&slot->producer_pid, (uint32_t)pid,
                          memory_order_relaxed);
    /* EMPTY is the fresh-vacancy state. COMMITTED is accepted as a stale
     * leftover: the caller has verified sequence == ticket (vacant), and a
     * live commit always publishes sequence == ticket + 1 under release
     * ordering, so any COMMITTED observed at a vacant sequence belongs to
     * the turn one capacity-step back — its release published the vacancy
     * without this lifecycle state having been reset (a losing release
     * claim restored by the acquisition-side heal). Accepting it lets the
     * recycled turn be claimed normally instead of deadlocking behind a
     * state the hole healer cannot poison. POISONED (healer skip-mark)
     * still fails closed so the caller retries with a fresh ticket. */
    uint32_t expected =
        atomic_load_explicit(&slot->state, memory_order_acquire);
    if (expected != RBIPC_SLOT_EMPTY && expected != RBIPC_SLOT_COMMITTED) {
        return false;
    }
    return atomic_compare_exchange_strong_explicit(
        &slot->state, &expected, RBIPC_SLOT_RESERVED, memory_order_release,
        memory_order_relaxed);
}

RBIPC_LEAF
bool rbipc_slot_commit(rbipc_slot_t *slot, uint64_t ticket, uint32_t len) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slot)))
        return false;
    /* The ->COMMITTED state CAS is the commit linearization point: the audit
     * poisoners CAS EMPTY/RESERVED/RESERVING -> POISONED, so whoever wins the
     * state CAS owns the turn. If the poisoner won, the sequence was already
     * advanced to ticket + 1 and consumers skip this turn; the caller must
     * abort instead of publishing over the poison. EMPTY is also accepted:
     * the cooperative wait-free help path commits slots that were claimed via
     * the write-ticket FAA but never marked reserved by a producer. */
    uint32_t expected =
        atomic_load_explicit(&slot->state, memory_order_acquire);
    for (;;) {
        /* Only EMPTY and RESERVED can transition to COMMITTED. POISONED (or
         * any other value, e.g. a double commit on an already-COMMITTED
         * slot) fails closed instead of spinning forever on a state that can
         * never win the CAS. */
        if (expected != RBIPC_SLOT_EMPTY && expected != RBIPC_SLOT_RESERVED) {
            return false;
        }
        if (expected == RBIPC_SLOT_EMPTY) {
            /* Help-path acceptance (write-ticket FAA'd but never marked
             * reserved) requires the slot to still be vacant FOR THIS TURN:
             * the sequence must read @p ticket. An EMPTY slot with a stale
             * sequence is a turn whose release claim was already won and
             * whose sequence advance is still mid-flight (the vacate claim
             * clears the state before the sequence CAS); committing over it
             * would publish a transient COMMITTED with a mismatched
             * sequence, letting a concurrent release helper for the OLD turn
             * win the claim CAS in between and corrupt the turn arbitration
             * (observed as a release sequence-CAS failure against
             * ticket + capacity followed by a spurious consumer
             * RBIPC_ERR_POISONED). */
            uint64_t seq_now =
                atomic_load_explicit(&slot->sequence, memory_order_acquire);
            if (seq_now != ticket) {
                return false;
            }
        }
        if (atomic_compare_exchange_strong_explicit(
                &slot->state, &expected, RBIPC_SLOT_COMMITTED,
                memory_order_acq_rel, memory_order_acquire)) {
            break;
        }
        /* expected now holds the actual value; re-check for a concurrent
         * poison before retrying. */
    }
    atomic_store_explicit(&slot->len, len, memory_order_relaxed);
    /* The sequence CAS completes the ownership proof: the state CAS alone
     * cannot detect a turn that was poisoned, skipped by consumers, released,
     * and recycled while this commit was in flight (the recycled slot is
     * EMPTY again, so the state CAS would win and a blind store would then
     * publish a backward sequence into the recycled turn). */
    uint64_t expected_seq = ticket;
    if (!atomic_compare_exchange_strong_explicit(
            &slot->sequence, &expected_seq, ticket + 1, memory_order_release,
            memory_order_relaxed)) {
        uint32_t committed = RBIPC_SLOT_COMMITTED;
        (void)atomic_compare_exchange_strong_explicit(
            &slot->state, &committed, RBIPC_SLOT_EMPTY, memory_order_release,
            memory_order_relaxed);
        return false;
    }
    return true;
}

RBIPC_LEAF
bool rbipc_slot_poison(rbipc_slot_t *slot, uint64_t ticket) {
    return rbipc_slot_poison_ex(slot, ticket, false);
}

RBIPC_LEAF
bool rbipc_slot_poison_ex(rbipc_slot_t *slot, uint64_t ticket,
                          bool unclaimed_only) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slot)))
        return false;
    uint64_t seq = atomic_load_explicit(&slot->sequence, memory_order_acquire);
    if (seq != ticket) {
        return false;
    }
    if (unclaimed_only) {
        /* Arbitrate in the same domain as rbipc_slot_mark_reserved(): a
         * single state CAS makes the poison atomic with a concurrent mark,
         * so a producer that claims and marks the turn between the healer's
         * unclaimed snapshot and this poison keeps ownership and commits
         * normally. COMMITTED is accepted alongside EMPTY as a stale
         * leftover at a vacant sequence (see rbipc_slot_mark_reserved): no
         * live commit can exist at sequence == ticket, so poisoning it is
         * the skip-mark, not a clobber. After this CAS wins, no rival can
         * advance the sequence (mark_reserved and the commit state CAS both
         * fail against POISONED), so the sequence CAS below cannot fail for
         * a recycled turn — the restore is defense in depth only. */
        uint32_t expected_state =
            atomic_load_explicit(&slot->state, memory_order_acquire);
        if (expected_state != RBIPC_SLOT_EMPTY &&
            expected_state != RBIPC_SLOT_COMMITTED) {
            return false;
        }
        if (!atomic_compare_exchange_strong_explicit(
                &slot->state, &expected_state, RBIPC_SLOT_POISONED,
                memory_order_release, memory_order_acquire)) {
            return false;
        }
        uint64_t expected_seq = ticket;
        if (atomic_compare_exchange_strong_explicit(
                &slot->sequence, &expected_seq, ticket + 1,
                memory_order_release, memory_order_relaxed)) {
            return true;
        }
        /* The turn was released and recycled concurrently (sequence advanced
         * to ticket + capacity); restore the state so a recycled turn is
         * never left corrupted. */
        uint32_t poisoned_state = RBIPC_SLOT_POISONED;
        (void)atomic_compare_exchange_strong_explicit(
            &slot->state, &poisoned_state, RBIPC_SLOT_EMPTY,
            memory_order_release, memory_order_relaxed);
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
    /* Publish the timestamp BEFORE the pid (M-m, release on the pid store):
     * a lease auditor that observes consumer_pid > 0 must never be able to
     * read a STALE acquire_timestamp_ns from the previous turn and revoke a
     * just-acquired lease. The pid release-store pairs with the auditor's
     * acquire-load of consumer_pid. */
    atomic_store_explicit(&slot->acquire_timestamp_ns, timestamp_ns,
                          memory_order_relaxed);
    atomic_store_explicit(&slot->consumer_pid, (uint32_t)pid,
                          memory_order_release);
}

/**
 * @brief Reset a recovered slot back to the vacant EMPTY state.
 *
 * @details Clears producer/consumer ownership and length, marks the slot EMPTY,
 * and advances its sequence to @p next_seq so the slot becomes claimable again.
 * Caller must have already cleared @c consumer_pid via a successful CAS.
 *
 * @param[in,out] slot         Slot descriptor to reset.
 * @param[in,out] seq_ptr      Authoritative sequence word to CAS (trusted-SoA
 *                             rings pass the soa_seqs entry; all other layouts
 *                             pass &slot->sequence).
 * @param[in]     expected_seq Expected sequence word for CAS validation.
 * @param[in]     next_seq     Sequence value to publish (packed or plain).
 */
RBIPC_INLINE bool rbipc_slot_reset_to_vacant_cas(rbipc_slot_t *slot,
                                                 RBIPC_ATOMIC(uint64_t) *
                                                     seq_ptr,
                                                 uint64_t expected_seq,
                                                 uint64_t next_seq) {
    atomic_store_explicit(&slot->producer_pid, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->acquire_timestamp_ns, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->len, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->state, RBIPC_SLOT_EMPTY, memory_order_release);
    return atomic_compare_exchange_strong_explicit(
        seq_ptr, &expected_seq, next_seq, memory_order_release,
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
        return rbipc_slot_reset_to_vacant_cas(slot, &slot->sequence, seq_before,
                                              next_seq);
    }
    return false;
}

RBIPC_LEAF
bool rbipc_slot_recover_expired_lease_ex(rbipc_slot_t *slot,
                                         RBIPC_ATOMIC(uint64_t) * seq_ptr,
                                         uint64_t target_vacant_ticket,
                                         uint64_t lease_timeout_ns,
                                         uint64_t now_ns, bool is_packed) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slot) || rbipc_is_null(seq_ptr) ||
                       lease_timeout_ns == 0))
        return false;
    uint64_t seq_before = atomic_load_explicit(seq_ptr, memory_order_acquire);
    if (rbipc_slot_is_vacant_any(seq_before, target_vacant_ticket, is_packed)) {
        return false;
    }
    uint32_t cpid =
        atomic_load_explicit(&slot->consumer_pid, memory_order_acquire);
    if (cpid > 0) {
        uint64_t acquired_ts = atomic_load_explicit(&slot->acquire_timestamp_ns,
                                                    memory_order_relaxed);
        if (acquired_ts > 0 && now_ns > acquired_ts &&
            (now_ns - acquired_ts) >= lease_timeout_ns) {
            if (atomic_load_explicit(seq_ptr, memory_order_acquire) !=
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
            if (atomic_load_explicit(seq_ptr, memory_order_acquire) !=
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
            return rbipc_slot_reset_to_vacant_cas(slot, seq_ptr, seq_before,
                                                  next_seq);
        }
    }
    return false;
}

/**
 * @brief Undo a vacate claim whose turn was recycled mid-release.
 *
 * @details Called by @ref rbipc_slot_release_ex after the claim's state CAS
 *          won but the turn provably left the releaser's hands (the
 *          sequence word no longer reads ticket + 1). @p observed_seq is the
 *          sequence value observed after the claim (the re-verification
 *          load, or the value the failed sequence CAS wrote back). At
 *          observed_seq == ticket + capacity + 1 the recycled turn
 *          (ticket + capacity) is fully committed: its payload and length
 *          are published release-ordered by its commit's sequence CAS, so
 *          restoring COMMITTED is the unique correct lifecycle value. The
 *          restore races only with the acquisition-side heal
 *          (@ref rbipc_slot_heal_committed_state), which performs the
 *          identical CAS — both converge on COMMITTED. At any other
 *          sequence the slot has moved further and its current owner's
 *          lifecycle state is authoritative; at a vacant sequence EMPTY (the
 *          claim's own publication) is benign because
 *          @ref rbipc_slot_mark_reserved accepts a stale COMMITTED and the
 *          hole healer poisons vacant-sequence holes in either state.
 *
 * @param[in,out] slot         Direct pointer to slot descriptor.
 * @param[in]     ticket       Ticket of the abandoned release.
 * @param[in]     capacity     Ring capacity (turn step distance).
 * @param[in]     observed_seq Sequence word observed after the claim.
 */
RBIPC_INLINE void rbipc_slot_release_claim_undo(rbipc_slot_t *slot,
                                                uint64_t ticket,
                                                uint32_t capacity,
                                                uint64_t observed_seq) {
    if (observed_seq == ticket + 1ULL + (uint64_t)capacity) {
        uint32_t expected_state = RBIPC_SLOT_EMPTY;
        (void)atomic_compare_exchange_strong_explicit(
            &slot->state, &expected_state, RBIPC_SLOT_COMMITTED,
            memory_order_acq_rel, memory_order_acquire);
    }
}

RBIPC_LEAF
bool rbipc_slot_release_ex(rbipc_slot_t *slot, uint64_t ticket,
                           uint32_t capacity, pid_t expected_pid) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slot)))
        return false;
    /* Release-side ownership proof (BUG-6): the turn must still carry the
     * committed sequence ticket + 1. A stale or double release (the turn was
     * already released, skipped by a consumer, or revoked by the lease
     * auditor) fails closed here instead of blindly storing a backward
     * sequence into a recycled turn. */
    uint64_t expected_seq = ticket + 1ULL;
    if (atomic_load_explicit(&slot->sequence, memory_order_acquire) !=
        expected_seq) {
        return false;
    }
    uint32_t cpid = (uint32_t)expected_pid;
    if (cpid > 0) {
        uint32_t current_cpid = cpid;
        if (!atomic_compare_exchange_strong_explicit(
                &slot->consumer_pid, &current_cpid, 0, memory_order_acq_rel,
                memory_order_relaxed)) {
            return false;
        }
    }
    /* Vacate claim (double-release arbitration): CAS the lifecycle state to
     * EMPTY before any field clear. Only COMMITTED (a consumed turn) and
     * POISONED (consumer skip-release of a poisoned turn) may transition. A
     * concurrent double release (wait-free helper vs poster arbitration)
     * loses this CAS against the winner's EMPTY and must write NOTHING
     * further: a blind late store would land after the winner's sequence
     * advance (ticket + 1 -> ticket + capacity) and corrupt the recycled
     * turn — observed as RBIPC_ERR_POISONED with state=EMPTY while the next
     * consumer's sequence read is already ticket + 1. With lease arbitration
     * active (expected_pid > 0) the consumer_pid CAS above is the primary
     * arbiter and the loser never reaches this claim. */
    uint32_t st = atomic_load_explicit(&slot->state, memory_order_acquire);
    if (st != RBIPC_SLOT_COMMITTED && st != RBIPC_SLOT_POISONED) {
        return false;
    }
    uint32_t expected_state = st;
    if (!atomic_compare_exchange_strong_explicit(
            &slot->state, &expected_state, RBIPC_SLOT_EMPTY,
            memory_order_acq_rel, memory_order_acquire)) {
        return false;
    }
    /* Turn-recycling guard: the vacate claim arbitrates the lifecycle state,
     * which is turn-agnostic. A releaser preempted between the sequence gate
     * above and this claim can resume after its turn was released, recycled,
     * and RE-COMMITTED — the recycled turn's COMMITTED state satisfies the
     * claim CAS — and would then clear the recycled turn's ownership fields
     * before failing its own sequence CAS, leaving state=EMPTY with
     * sequence == ticket + 1 (observed as RBIPC_ERR_POISONED on the recycled
     * turn's acquisition). Re-verify the turn before touching anything; on a
     * mismatch the turn left our hands and the claim must be undone. */
    if (atomic_load_explicit(&slot->sequence, memory_order_acquire) !=
        expected_seq) {
        rbipc_slot_release_claim_undo(slot, ticket, capacity, expected_seq);
        return false;
    }
    if (cpid == 0) {
        atomic_store_explicit(&slot->consumer_pid, 0, memory_order_relaxed);
    }
    atomic_store_explicit(&slot->producer_pid, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->acquire_timestamp_ns, 0, memory_order_relaxed);
    /* The sequence CAS is the release linearization point and arbitrates
     * against the audit engine's lease-revocation / dead-consumer recovery
     * CAS on the same word; the release ordering publishes the field clears
     * before vacancy becomes visible. This CAS is uncontended by
     * construction: while the vacate claim is held (state == EMPTY) no
     * commit can win (the help-path EMPTY acceptance is sequence-gated to
     * the committed turn), no poisoner can win (its sequence gate reads
     * ticket, not ticket + 1), and no rival release can win (the claim CAS
     * already arbitrated). */
    if (!atomic_compare_exchange_strong_explicit(
            &slot->sequence, &expected_seq, ticket + (uint64_t)capacity,
            memory_order_release, memory_order_relaxed)) {
        /* Preempted past the re-verification: the turn recycled under the
         * claim anyway (the failed CAS wrote the observed sequence into
         * expected_seq). Undo the claim identically. */
        rbipc_slot_release_claim_undo(slot, ticket, capacity, expected_seq);
        return false;
    }
    return true;
}
