/**
 * @file rbipc_slot.h
 * @brief Slot state machine, sequence progression, and peer crash recovery
 * routines.
 *
 * @details Implements atomic transitions between EMPTY, RESERVED, COMMITTED,
 * and POISONED states using acquire/release memory semantics, and provides
 * process liveness auditing.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_SLOT_H
#define RBIPC_SLOT_H

#include "rbipc.h"
#include "rbipc_attr.h"
#include "rbipc_audit.h"

#include <sys/types.h>

/**
 * @brief Initialize all slot descriptors across the shared memory slot table.
 *
 * @details Resets sequence numbers to match their slot index, marks state as
 * EMPTY, and clears producer PIDs and length counters.
 *
 * @param[out] slots    Pointer to the base of the cache-line aligned slot
 * descriptor array.
 * @param[in]  capacity Total number of slots to initialize.
 */
RBIPC_INTERNAL RBIPC_LEAF void rbipc_slot_init_table(
    rbipc_slot_t *RBIPC_RESTRICT slots, uint32_t capacity);

RBIPC_INTERNAL RBIPC_LEAF void rbipc_slot_init_table_ex(
    rbipc_slot_t *RBIPC_RESTRICT slots, uint32_t capacity, bool is_packed);

/**
 * @brief Pack sequence, length, and state into a single 64-bit atomic word.
 *
 * @details Format specification:
 *  - Bits [63:16] (48 bits): Monotonic Vyukov sequence turn counter. Provides
 *    @f$ 2^{48} \approx 2.81 \times 10^{14} @f$ turns (~325 days continuous
 *    operation at 10M msgs/sec before wrap).
 *  - Bits [15:4] (12 bits): Payload length (0 to 4,095 bytes,
 *    @ref RBIPC_PACKED_MAX_LEN). Trade-off: enables single-store atomic
 *    publication on producer commit and single-shift SIMD vector turn scanning,
 *    eliminating the secondary store to slot->len while bounding payloads to 4
 * KiB.
 *  - Bits [3:0] (4 bits): Slot lifecycle state flags (@ref RBIPC_SLOT_EMPTY,
 *    @ref RBIPC_SLOT_RESERVED, @ref RBIPC_SLOT_COMMITTED, @ref
 * RBIPC_SLOT_POISONED).
 *
 * @param[in] seq   Monotonic sequence turn counter.
 * @param[in] len   Payload byte length (clamped to @ref RBIPC_PACKED_MAX_LEN).
 * @param[in] state Slot lifecycle state flags.
 *
 * @return 64-bit composite packed descriptor word.
 */
RBIPC_INLINE uint64_t rbipc_slot_pack(uint64_t seq, uint32_t len,
                                      uint32_t state) {
    uint64_t l = RBIPC_LIKELY(len <= RBIPC_PACKED_MAX_LEN)
                     ? (uint64_t)len
                     : (uint64_t)RBIPC_PACKED_MAX_LEN;
    return ((seq << RBIPC_PACKED_SEQ_SHIFT) & RBIPC_PACKED_SEQ_MASK) |
           ((l << RBIPC_PACKED_LEN_SHIFT) & RBIPC_PACKED_LEN_MASK) |
           ((uint64_t)state & RBIPC_PACKED_STATE_MASK);
}

/**
 * @brief Extract the 48-bit sequence turn counter from a 64-bit packed
 * descriptor.
 */
RBIPC_INLINE uint64_t rbipc_slot_unpack_seq(uint64_t packed) {
    return packed >> RBIPC_PACKED_SEQ_SHIFT;
}

/**
 * @brief Evaluate whether a claimed turn's descriptor word still advertises
 * the turn as writable-unclaimed by its owning producer.
 *
 * @details A claimed-but-unmarked turn can be stolen while its producer is
 * preempted: the ticket-hole healer poisons it and the consumer that skips it
 * releases the slot, moving the descriptor word past this generation (a
 * wait-free helper's empty commit has the same effect). The word only moves
 * forward, so the turn can never be written again; consumers skip it via the
 * poison. Producers must detect this and exclude the turn from the
 * reservation instead of waiting for a vacancy that will never return.
 *
 * @param[in] word      Descriptor word loaded from the turn's slot at the
 *                      scan-consistent location (SoA sequence entry in SoA
 *                      layout, slot sequence word otherwise).
 * @param[in] ticket    Claimed turn number.
 * @param[in] is_packed True for the packed 64-bit descriptor layout.
 * @return true if @p word still advertises @p ticket as writable-unclaimed
 *         (split layout: word == ticket; packed layout: word ==
 *         pack(ticket, 0, EMPTY)).
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_slot_turn_writable(uint64_t word,
                                                       uint64_t ticket,
                                                       bool is_packed) {
    return word ==
           (is_packed ? rbipc_slot_pack(ticket, 0U, RBIPC_SLOT_EMPTY) : ticket);
}

/**
 * @brief Evaluate whether a claimed turn was stolen from its producer.
 *
 * @details Complement of @ref rbipc_slot_turn_writable for contexts where the
 * turn's slot may legitimately still be held by the previous generation
 * (producer blocking waits): a descriptor word whose turn field is strictly
 * AHEAD of the claimed ticket means the turn was completed by someone else
 * (ticket-hole healer poison + consumer skip-release, or a wait-free helper's
 * empty commit) and can never be written by this producer. A word BEHIND the
 * ticket is not stolen: the previous generation is still being consumed and
 * the producer must keep waiting for the vacancy.
 *
 * @param[in] word      Descriptor word loaded from the turn's slot at the
 *                      scan-consistent location (SoA sequence entry in SoA
 *                      layout, slot sequence word otherwise).
 * @param[in] ticket    Claimed turn number.
 * @param[in] is_packed True for the packed 64-bit descriptor layout.
 * @return true if the word's turn field is ahead of @p ticket (wrapped
 *         comparison; ahead distance must stay below 2^47 turns).
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_slot_turn_stolen(uint64_t word,
                                                     uint64_t ticket,
                                                     bool is_packed) {
    if (!is_packed) {
        return (int64_t)(word - ticket) > 0;
    }
    uint64_t turn = word >> RBIPC_PACKED_SEQ_SHIFT;
    uint64_t masked = ticket & RBIPC_PACKED_SEQ_TURN_MASK;
    return (int64_t)((turn - masked) << RBIPC_PACKED_SEQ_SHIFT) > 0;
}

/**
 * @brief Extract the 12-bit payload length (0 to 4,095 bytes) from a 64-bit
 * packed descriptor.
 */
RBIPC_INLINE uint32_t rbipc_slot_unpack_len(uint64_t packed) {
    return (uint32_t)((packed & RBIPC_PACKED_LEN_MASK) >>
                      RBIPC_PACKED_LEN_SHIFT);
}

/**
 * @brief Extract the 4-bit state flags from a 64-bit packed descriptor.
 */
RBIPC_INLINE uint32_t rbipc_slot_unpack_state(uint64_t packed) {
    return (uint32_t)(packed & RBIPC_PACKED_STATE_MASK);
}

RBIPC_INTERNAL RBIPC_LEAF bool rbipc_slot_commit_packed(rbipc_slot_t *slot,
                                                        uint64_t ticket,
                                                        uint32_t len);

RBIPC_INTERNAL RBIPC_LEAF bool rbipc_slot_poison_packed(rbipc_slot_t *slot,
                                                        uint64_t ticket);

/**
 * @brief Packed-layout variant of rbipc_slot_poison_ex().
 *
 * @details With @p unclaimed_only set, the claim is arbitrated on the Tier-1
 * state field first (EMPTY -> POISONED CAS, the same domain as the packed
 * mark) because a marked-but-uncommitted packed turn still reads
 * pack(ticket, 0, EMPTY) in the packed word — the word alone cannot
 * distinguish claimed from unclaimed. If a packed producer wins the word CAS
 * concurrently (the packed commit does not consult the Tier-1 state field),
 * the producer owns the turn and the state field is restored.
 *
 * @param[in,out] slot            Direct pointer to slot descriptor.
 * @param[in]     ticket          Reserving ticket number.
 * @param[in]     unclaimed_only  Only poison turns never marked RESERVED.
 *
 * @return true if slot was successfully transitioned to POISONED; false if
 * already committed/released or (with @p unclaimed_only) claimed by a
 * producer.
 */
RBIPC_INTERNAL RBIPC_LEAF bool rbipc_slot_poison_packed_ex(rbipc_slot_t *slot,
                                                           uint64_t ticket,
                                                           bool unclaimed_only);

RBIPC_INTERNAL RBIPC_LEAF bool rbipc_slot_release_packed(rbipc_slot_t *slot,
                                                         uint64_t ticket,
                                                         uint32_t capacity);

/**
 * @brief Audit whether a peer process with the specified PID is currently
 * alive.
 *
 * @details Delegates to rbipc_audit_is_peer_alive.
 *
 * @param[in] pid Process identifier to probe.
 *
 * @return true if the process exists or permission is denied (indicating
 * process is alive); false if ESRCH is returned (confirming process is
 * dead/terminated).
 */
RBIPC_NODISCARD RBIPC_INLINE bool rbipc_slot_is_peer_alive(pid_t pid) {
    return rbipc_audit_is_peer_alive(pid);
}

/**
 * @brief Atomically transition a slot descriptor to RESERVING state.
 *
 * @details Pre-reserves slot before acquiring the write ticket to close PID
 * registration races.
 *
 * @param[in,out] slot Direct pointer to slot descriptor.
 * @param[in]     pid  Process identifier of reserving producer.
 */
RBIPC_INTERNAL RBIPC_LEAF void rbipc_slot_mark_reserving(rbipc_slot_t *slot,
                                                         pid_t pid);

/**
 * @brief Atomically transition a slot descriptor from EMPTY to RESERVED state.
 *
 * @details Stores the producer PID and CASes @ref RBIPC_SLOT_EMPTY to
 * @ref RBIPC_SLOT_RESERVED with release ordering. The CAS is the ownership
 * linearization point against the ticket-hole healer
 * (@ref rbipc_audit_check_and_heal_ticket_hole_ex): if the healer poisoned
 * the slot between the producer's
 * write-ticket claim and this call (producer preempted longer than
 * @ref RBIPC_TICKET_HOLE_GRACE_NS), the CAS fails and the caller must abort
 * the reservation (the slot's sequence was already advanced to `ticket + 1`,
 * so consumers skip the turn and the ring stays consistent).
 *
 * @param[in,out] slot Direct pointer to slot descriptor.
 * @param[in]     pid  Process identifier of reserving producer.
 *
 * @return true if the slot transitioned EMPTY->RESERVED, false if the slot
 *         was poisoned or is otherwise not in the EMPTY state.
 */
RBIPC_INTERNAL RBIPC_LEAF bool rbipc_slot_mark_reserved(rbipc_slot_t *slot,
                                                        pid_t pid);

/**
 * @brief Atomically commit a written slot payload and publish it to waiting
 * consumers.
 *
 * @details CASes slot state to @ref RBIPC_SLOT_COMMITTED (the commit
 * linearization point against the audit poisoners), stores the payload byte
 * length with relaxed ordering, and publishes `sequence = ticket + 1` with a
 * release Compare-And-Swap on the sequence word — the second half of the
 * ownership proof, which fails (rolling the state back) if the turn was
 * poisoned, skipped, released, and recycled while the commit was in flight.
 *
 * @param[in,out] slot   Direct pointer to slot descriptor.
 * @param[in]     ticket Reserving ticket number.
 * @param[in]     len    Actual payload byte length written.
 *
 * @return true if the slot transitioned to COMMITTED and the sequence
 *         was published, false if the slot was poisoned (caller must abort
 *         the write; the turn is skipped by consumers).
 */
RBIPC_INTERNAL RBIPC_LEAF bool rbipc_slot_commit(rbipc_slot_t *slot,
                                                 uint64_t ticket, uint32_t len);

/**
 * @brief Transition an uncommitted or orphaned slot to POISONED state.
 *
 * @details Executes a compare-and-swap from RESERVED to POISONED. If
 * successful, advances the sequence to `ticket + 1` so consumers can safely
 * bypass the slot without deadlock.
 *
 * @param[in,out] slot   Direct pointer to slot descriptor.
 * @param[in]     ticket Reserving ticket number.
 *
 * @return true if slot was successfully transitioned to POISONED; false if
 * already committed/released.
 */
RBIPC_INTERNAL RBIPC_LEAF bool rbipc_slot_poison(rbipc_slot_t *slot,
                                                 uint64_t ticket);

/**
 * @brief Transition a slot to POISONED, optionally restricted to unclaimed
 * turns.
 *
 * @details With @p unclaimed_only set, the poison arbitrates in the same
 * domain as rbipc_slot_mark_reserved(): a single EMPTY -> POISONED state CAS
 * (non-packed) or state CAS followed by the packed word CAS (packed) makes
 * the poisoner's decision atomic with a concurrent mark. This closes the
 * ticket-hole healer's snapshot->poison TOCTOU: a producer that claims and
 * marks a turn between the healer's unclaimed snapshot and the poison keeps
 * ownership and commits normally (the "hole" self-heals). Without the
 * restriction, a live producer's RESERVED turn can be stolen, its commit
 * fails with RBIPC_ERR_BUSY, and callers that treat reserve/commit errors as
 * fatal drop messages and strand consumers.
 *
 * @param[in,out] slot            Direct pointer to slot descriptor.
 * @param[in]     ticket          Reserving ticket number.
 * @param[in]     unclaimed_only  Only poison turns that were never marked
 *                                RESERVED by a producer (ticket-hole healing);
 *                                false also allows orphaned RESERVED/RESERVING
 *                                turns (dead-producer recovery, owner abort).
 *
 * @return true if slot was successfully transitioned to POISONED; false if
 * already committed/released or (with @p unclaimed_only) claimed by a
 * producer.
 */
RBIPC_INTERNAL RBIPC_LEAF bool rbipc_slot_poison_ex(rbipc_slot_t *slot,
                                                    uint64_t ticket,
                                                    bool unclaimed_only);

/**
 * @brief Stamp slot with consumer ownership on acquisition.
 *
 * @param[in,out] slot         Direct pointer to slot descriptor.
 * @param[in]     pid          Process identifier of acquiring consumer.
 * @param[in]     timestamp_ns Monotonic timestamp in nanoseconds.
 */
RBIPC_INTERNAL RBIPC_LEAF void rbipc_slot_mark_acquired(rbipc_slot_t *slot,
                                                        pid_t pid,
                                                        uint64_t timestamp_ns);

/**
 * @brief Recovers an unreleased slot held by a dead consumer peer.
 *
 * @details If holding consumer PID is dead, resets slot state to EMPTY,
 * clears consumer/producer fields, and advances slot sequence to make it
 * vacant.
 *
 * @param[in,out] slot      Direct pointer to slot descriptor.
 * @param[in]     ticket    Producer ticket attempting to claim this slot.
 * @param[in]     is_packed True if ring buffer utilizes Tier 3 64-bit packed
 * descriptors.
 *
 * @return true if slot was recovered from dead consumer; false otherwise.
 */
RBIPC_INTERNAL RBIPC_LEAF bool rbipc_slot_recover_dead_consumer_ex(
    rbipc_slot_t *slot, uint64_t ticket, bool is_packed);

RBIPC_INTERNAL RBIPC_LEAF bool rbipc_slot_recover_expired_lease_ex(
    rbipc_slot_t *slot, RBIPC_ATOMIC(uint64_t) * seq_ptr,
    uint64_t target_vacant_ticket, uint64_t lease_timeout_ns, uint64_t now_ns,
    bool is_packed);

/**
 * @brief Heal a torn release claim observed at a committed sequence.
 *
 * @details Loads the slot lifecycle state and, when it reads EMPTY at a
 *          committed sequence (the caller has loaded
 *          @c sequence == ticket + 1 with acquire ordering), restores
 *          COMMITTED via a single CAS and returns the authoritative state.
 *          EMPTY at a committed sequence is provably a torn release claim
 *          and never a legitimate lifecycle value: the poisoners are
 *          sequence-gated to the vacant turn (sequence == ticket) and no
 *          producer can mark the slot RESERVED (vacancy requires
 *          sequence == ticket + capacity). A releaser that won the
 *          vacate-claim state CAS against a recycled turn's COMMITTED and
 *          then lost its own sequence CAS publishes exactly this state. The
 *          commit's payload and length are intact and visible (release
 *          -ordered by the commit's sequence CAS the caller already
 *          observed), so COMMITTED is the unique correct value. Losing the
 *          restore CAS means a concurrent healer won; the failed CAS writes
 *          the observed value back and it is returned as authoritative.
 *
 * @param[in,out] slot Direct pointer to slot descriptor.
 *
 * @return The authoritative lifecycle state after the heal attempt.
 */
RBIPC_INLINE uint32_t rbipc_slot_heal_committed_state(rbipc_slot_t *slot) {
    uint32_t state = atomic_load_explicit(&slot->state, memory_order_acquire);
    if (RBIPC_LIKELY(state != RBIPC_SLOT_EMPTY)) {
        return state;
    }
    uint32_t expected = RBIPC_SLOT_EMPTY;
    if (atomic_compare_exchange_strong_explicit(
            &slot->state, &expected, RBIPC_SLOT_COMMITTED, memory_order_acq_rel,
            memory_order_acquire)) {
        return RBIPC_SLOT_COMMITTED;
    }
    return expected;
}

/**
 * @brief Release a consumed slot back to the ring buffer with expected consumer
 * PID validation.
 *
 * @details Resets state to @ref RBIPC_SLOT_EMPTY, clears PID and length, and
 * advances the sequence to `ticket + capacity` with release memory ordering.
 *
 * @param[in,out] slot         Direct pointer to slot descriptor.
 * @param[in]     ticket       Acquired ticket number being released.
 * @param[in]     capacity     Total ring buffer capacity (turn step distance).
 * @param[in]     expected_pid Expected consumer PID (or 0 to bypass PID
 * validation).
 *
 * @return true on successful release; false if consumer PID mismatch.
 */
RBIPC_INTERNAL RBIPC_LEAF bool rbipc_slot_release_ex(rbipc_slot_t *slot,
                                                     uint64_t ticket,
                                                     uint32_t capacity,
                                                     pid_t expected_pid);

/**
 * @brief Release a consumed slot back to the ring buffer for producer
 * recycling.
 *
 * @details Resets state to @ref RBIPC_SLOT_EMPTY, clears PID and length, and
 * advances the sequence to `ticket + capacity` with release memory ordering.
 *
 * @param[in,out] slot     Direct pointer to slot descriptor.
 * @param[in]     ticket   Acquired ticket number being released.
 * @param[in]     capacity Total ring buffer capacity (turn step distance).
 */
RBIPC_INLINE void rbipc_slot_release(rbipc_slot_t *slot, uint64_t ticket,
                                     uint32_t capacity) {
    (void)rbipc_slot_release_ex(slot, ticket, capacity, 0);
}

#endif /* RBIPC_SLOT_H */
