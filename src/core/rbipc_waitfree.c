/**
 * @file rbipc_waitfree.c
 * @brief Implementation of Bounded Wait-Free Concurrent Queue (wCQ) helping
 * mechanics.
 *
 * @details Implements the dual-path wCQ algorithm: fast-path turn reservation
 * with thresholded cooperative slow-path helping, ensuring deterministic O(P)
 * step bounds under thread contention and OS scheduler preemption.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc.h"
#include "rbipc_internal.h"
#include "rbipc_io.h"
#include "rbipc_audit.h"
#include "rbipc_cxl.h"
#include "rbipc_mpk.h"
#include "rbipc_waitfree.h"
#include "rbipc_slot.h"
#include "rbipc_sync.h"
#include "rbipc_arch.h"

#include <string.h>

/**
 * @brief Initialize all helper slots in the cooperative helping table.
 */
void rbipc_waitfree_init_table(rbipc_help_slot_t *table, uint32_t count) {
    if (!table || count == 0) {
        return;
    }
    uint32_t limit =
        count > RBIPC_HELP_MAX_PEERS ? RBIPC_HELP_MAX_PEERS : count;
    for (uint32_t i = 0; i < limit; ++i) {
        atomic_init(&table[i].ticket, UINT64_MAX);
        atomic_init(&table[i].state, RBIPC_HELP_IDLE);
        atomic_init(&table[i].op, 0);
        atomic_init(&table[i].payload_len, 0);
        atomic_init(&table[i].owner_pid, 0);
        atomic_init(&table[i].helper_pid, 0);
        atomic_init(&table[i].reserved0, 0);
        atomic_init(&table[i].gen, 0);
        memset(table[i].inline_staging, 0, sizeof(table[i].inline_staging));
    }
}

/**
 * @brief Load a slot's sequence and compute the ticket masked to the stored
 * turn width.
 *
 * @details Isolates the descriptor-layout-dependent prologue (packed vs. plain
 * sequence extraction and 48-bit ticket masking) shared by the cooperative help
 * and direct-resolution paths.
 *
 * @param[in]  ring      Ring handle providing the packed-mode flag.
 * @param[in]  ticket    Ticket number to mask.
 * @param[out] out_seq   Receives the slot's current sequence turn.
 * @param[out] out_tmask Receives the ticket masked to the stored turn width.
 */
static void rbipc_waitfree_slot_seq_and_ticket(const rbipc_ring_t *ring,
                                               uint64_t ticket,
                                               uint64_t *out_seq,
                                               uint64_t *out_tmask) {
    uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
    uint64_t raw_seq = atomic_load_explicit(rbipc_ring_seq_ptr(ring, idx),
                                            memory_order_acquire);
    *out_seq = ring->is_packed ? rbipc_slot_unpack_seq(raw_seq) : raw_seq;
    *out_tmask =
        ring->is_packed ? (ticket & RBIPC_PACKED_SEQ_TURN_MASK) : ticket;
}

/**
 * @brief Saturating decrement of @c hdr->active_help_requests (safe against
 *        untrusted SHM underflow) with CXL persistence flush when enabled.
 */
static void rbipc_waitfree_dec_active_help(const rbipc_ring_t *ring) {
    if (!ring || !ring->hdr) {
        return;
    }
    uint32_t prev = atomic_load_explicit(&ring->hdr->active_help_requests,
                                         memory_order_relaxed);
    while (prev > 0U) {
        if (atomic_compare_exchange_weak_explicit(
                &ring->hdr->active_help_requests, &prev, prev - 1U,
                memory_order_acq_rel, memory_order_relaxed)) {
            if (RBIPC_UNLIKELY(ring->is_cxl)) {
                rbipc_clwb(&ring->hdr->active_help_requests);
                rbipc_clwb_fence();
            }
            break;
        }
    }
}

/**
 * @brief Registers the current process/thread in the cooperative helper array.
 */
int rbipc_waitfree_register_peer(rbipc_ring_t *ring) {
    if (RBIPC_UNLIKELY(!ring || !ring->help_slots)) {
        return RBIPC_ERR_INVAL;
    }

    uint32_t my_pid = (uint32_t)ring->cached_pid;
    for (uint32_t i = 0; i < RBIPC_HELP_MAX_PEERS; ++i) {
        uint32_t expected = 0;
        if (atomic_compare_exchange_strong_explicit(
                &ring->help_slots[i].owner_pid, &expected, my_pid,
                memory_order_acq_rel, memory_order_relaxed)) {
            ring->help_slot_index = i;
            atomic_store_explicit(&ring->help_slots[i].state, RBIPC_HELP_IDLE,
                                  memory_order_release);
            return RBIPC_OK;
        }
    }

    /* Second pass: reclaim help slots owned by crashed peers. */
    for (uint32_t i = 0; i < RBIPC_HELP_MAX_PEERS; ++i) {
        uint32_t owner = atomic_load_explicit(&ring->help_slots[i].owner_pid,
                                              memory_order_acquire);
        if (owner > 0 && owner != my_pid &&
            !rbipc_audit_is_peer_alive((pid_t)owner)) {
            if (atomic_compare_exchange_strong_explicit(
                    &ring->help_slots[i].owner_pid, &owner, my_pid,
                    memory_order_acq_rel, memory_order_relaxed)) {
                ring->help_slot_index = i;
                uint32_t old_state = atomic_exchange_explicit(
                    &ring->help_slots[i].state, RBIPC_HELP_IDLE,
                    memory_order_acq_rel);
                if (old_state == RBIPC_HELP_POSTED ||
                    old_state == RBIPC_HELP_IN_PROGRESS ||
                    old_state == RBIPC_HELP_COMPLETED) {
                    rbipc_waitfree_dec_active_help(ring);
                }
                return RBIPC_OK;
            }
        }
    }

    /* Helper slots saturated: signal caller instead of colliding with another
     * peer's slot. */
    ring->help_slot_index = UINT32_MAX;
    return RBIPC_ERR_FULL;
}

/**
 * @brief Unregisters the current process/thread from the cooperative helper
 * array.
 */
void rbipc_waitfree_unregister_peer(rbipc_ring_t *ring) {
    if (!ring || !ring->help_slots) {
        return;
    }
    if (ring->help_slot_index < RBIPC_HELP_MAX_PEERS) {
        uint32_t expected_pid = (uint32_t)ring->cached_pid;
        rbipc_help_slot_t *slot = &ring->help_slots[ring->help_slot_index];
        if (atomic_compare_exchange_strong_explicit(
                &slot->owner_pid, &expected_pid, 0, memory_order_acq_rel,
                memory_order_relaxed)) {
            atomic_store_explicit(&slot->state, RBIPC_HELP_IDLE,
                                  memory_order_release);
        }
        ring->help_slot_index = UINT32_MAX;
    }
}

/**
 * @brief Modular signed difference honoring 48-bit packed vs 64-bit plain
 * turns.
 */
RBIPC_INLINE int64_t rbipc_waitfree_turn_diff(uint64_t a, uint64_t b,
                                              bool is_packed) {
    uint64_t diff = a - b;
    if (!is_packed) {
        return (int64_t)diff;
    }
    uint64_t masked = diff & RBIPC_PACKED_SEQ_TURN_MASK;
    const uint64_t sign_bit = 1ULL << (64U - RBIPC_PACKED_SEQ_SHIFT - 1U);
    return ((masked & sign_bit) != 0ULL)
               ? (int64_t)(masked | ~RBIPC_PACKED_SEQ_TURN_MASK)
               : (int64_t)masked;
}

/**
 * @brief Generation-checked re-validation of a claimed IN_PROGRESS help
 *        request.
 *
 * @details Closes the descriptor-tear ABA: between a helper winning the
 *          POSTED -> IN_PROGRESS claim CAS and loading the descriptor, the
 *          poster may self-resolve and retire (leaving IN_PROGRESS), the
 *          stale-slot normalization of rbipc_waitfree_publish_request() may
 *          reclaim the slot, and a new poster may re-publish it with a fresh
 *          descriptor. Without this guard the stale helper executes a torn
 *          descriptor (e.g. old op with a newer ticket) — observed as a
 *          premature rbipc_read_release() on a committed turn the consumer
 *          never acquired (state cleared to EMPTY while sequence still reads
 *          ticket + 1, which the consumer's acquisition then reports as
 *          RBIPC_ERR_POISONED).
 *
 * @return true when the claim is still current (generation unchanged and
 *         state still IN_PROGRESS); false when the slot was reclaimed and
 *         the claimant must abandon it WITHOUT touching the descriptor or
 *         state (they now belong to a newer claim).
 */
static bool rbipc_waitfree_claim_is_current(const rbipc_help_slot_t *help,
                                            uint64_t gen) {
    if (atomic_load_explicit(&help->gen, memory_order_relaxed) != gen) {
        return false;
    }
    return atomic_load_explicit(&help->state, memory_order_acquire) ==
           RBIPC_HELP_IN_PROGRESS;
}

/**
 * @brief CAS write-back of a claimed help request's next state.
 *
 * @details Every helper-side state transition must be a CAS instead of a
 *          blind store: a reclaimed claim (stale-slot normalization moved the
 *          slot out of IN_PROGRESS and a newer poster re-published it) must
 *          not clobber the newer claim's PREPARING/POSTED state. A failed CAS
 *          means the claim was abandoned — the newer owner arbitrates the
 *          slot from here on.
 */
static void rbipc_waitfree_help_finish(rbipc_help_slot_t *help,
                                       uint32_t target) {
    uint32_t expected = RBIPC_HELP_IN_PROGRESS;
    (void)atomic_compare_exchange_strong_explicit(&help->state, &expected,
                                                  target, memory_order_acq_rel,
                                                  memory_order_acquire);
}

/**
 * @brief Perform cooperative assistance for a claimed WRITE help request.
 * @details Copies the staged payload into the ring slot and commits the write
 *          once the preceding turn has arrived; otherwise reverts to POSTED so
 *          the next scan cycle retries.
 */
static void rbipc_waitfree_help_write(rbipc_ring_t *ring,
                                      rbipc_help_slot_t *help, uint64_t gen,
                                      uint64_t ticket, uint64_t seq,
                                      uint64_t tmasked) {
    int64_t diff = rbipc_waitfree_turn_diff(seq, tmasked, ring->is_packed);
    if (diff == 0) {
        /* Re-validate the claim immediately before the side effect: a
         * reclaim between the claim CAS and here (poster self-resolved and
         * retired, publisher normalized the stale slot, a newer poster
         * re-published it) means this descriptor no longer belongs to us. */
        if (RBIPC_UNLIKELY(!rbipc_waitfree_claim_is_current(help, gen))) {
            return;
        }
        uint32_t len =
            atomic_load_explicit(&help->payload_len, memory_order_relaxed);
        if (RBIPC_UNLIKELY(len > ring->cached_slot_size)) {
            rbipc_waitfree_help_finish(help, RBIPC_HELP_IDLE);
            return;
        }
        /* Unified staging contract (v3.1): a POSTED WRITE descriptor implies
         * the poster already staged the payload into the ring slot buffer
         * (the reservation verified vacancy before staging); the helper only
         * publishes the commit. inline_staging is no longer part of the
         * protocol — the field remains reserved ABI v3 geometry. */
        int c_rc = rbipc_commit_write_nohelp(ring, ticket, len);
        if (RBIPC_LIKELY(c_rc == RBIPC_OK)) {
            atomic_store_explicit(&help->helper_pid, (uint32_t)ring->cached_pid,
                                  memory_order_relaxed);
            rbipc_waitfree_help_finish(help, RBIPC_HELP_COMPLETED);
        } else {
            /* Commit failed (e.g. invalid length); release help slot so the
             * poster does not observe false completion. */
            rbipc_waitfree_help_finish(help, RBIPC_HELP_IDLE);
        }
    } else if (diff > 0) {
        /* Already advanced by another peer or owner */
        rbipc_waitfree_help_finish(help, RBIPC_HELP_COMPLETED);
    } else {
        /* Preceding turn not yet arrived; revert to POSTED so next cycle
         * retries */
        rbipc_waitfree_help_finish(help, RBIPC_HELP_POSTED);
    }
}

/**
 * @brief Perform cooperative assistance for a claimed READ help request.
 * @details Marks the request COMPLETED once the slot has advanced to or past
 *          the target ready turn; otherwise reverts to POSTED for a later
 *          retry.
 */
static void rbipc_waitfree_help_read(rbipc_ring_t *ring,
                                     rbipc_help_slot_t *help, uint64_t gen,
                                     uint64_t seq, uint64_t tmasked) {
    /* A reclaimed claim must not write back into a re-published slot. */
    if (RBIPC_UNLIKELY(!rbipc_waitfree_claim_is_current(help, gen))) {
        return;
    }
    uint64_t ready_target =
        ring->is_packed ? ((tmasked + 1ULL) & RBIPC_PACKED_SEQ_TURN_MASK)
                        : (tmasked + 1ULL);
    if (rbipc_waitfree_turn_diff(seq, ready_target, ring->is_packed) >= 0) {
        atomic_store_explicit(&help->helper_pid, (uint32_t)ring->cached_pid,
                              memory_order_relaxed);
        rbipc_waitfree_help_finish(help, RBIPC_HELP_COMPLETED);
    } else {
        rbipc_waitfree_help_finish(help, RBIPC_HELP_POSTED);
    }
}

/**
 * @brief Perform cooperative assistance for a claimed READ_RELEASE help
 *        request (v3.1 production wire-up).
 *
 * @details A POSTED READ_RELEASE descriptor implies the poster has already
 *         copied the payload out of the slot, so the only remaining step of
 *         the read operation is the release (slot vacating, lease/SoA
 *         bookkeeping, producer wakeup). The helper performs
 *         rbipc_read_release() on the poster's behalf; the release CAS
 *         arbitrates poster vs helper, and a loser detects the
 *         already-released turn via the sequence word (the released turn's
 *         sequence advances by the ring capacity). Cross-process lease
 *         arbitration on leased rings cannot be rendered by a helper from
 *         another process (the lease CAS expects the poster's pid); such a
 *         request reverts to POSTED and the poster completes it when
 *         scheduled.
 */
static void rbipc_waitfree_help_read_release(rbipc_ring_t *ring,
                                             rbipc_help_slot_t *help,
                                             uint64_t gen, uint64_t ticket) {
    uint64_t seq = 0, tmasked = 0;
    rbipc_waitfree_slot_seq_and_ticket(ring, ticket, &seq, &tmasked);
    uint64_t released_target =
        ring->is_packed ? ((tmasked + (uint64_t)ring->cached_capacity) &
                           RBIPC_PACKED_SEQ_TURN_MASK)
                        : (tmasked + (uint64_t)ring->cached_capacity);
    /* Up-front resolution check: if the turn is already released (poster
     * self-released, or this claim was reclaimed and the descriptor no
     * longer belongs to us), never issue the release — a premature
     * rbipc_read_release() on a committed turn the consumer has not yet
     * acquired would clear the slot state while the sequence still reads
     * ticket + 1, which the consumer's acquisition reports as
     * RBIPC_ERR_POISONED. */
    if (rbipc_waitfree_turn_diff(seq, released_target, ring->is_packed) >= 0) {
        rbipc_waitfree_help_finish(help, RBIPC_HELP_COMPLETED);
        return;
    }
    /* Re-validate the claim immediately before the side effect. */
    if (RBIPC_UNLIKELY(!rbipc_waitfree_claim_is_current(help, gen))) {
        return;
    }
    int rc = rbipc_read_release(ring, ticket);
    if (RBIPC_LIKELY(rc == RBIPC_OK)) {
        atomic_store_explicit(&help->helper_pid, (uint32_t)ring->cached_pid,
                              memory_order_relaxed);
        rbipc_waitfree_help_finish(help, RBIPC_HELP_COMPLETED);
        return;
    }
    /* Lost the release race or lease arbitration failed: if the turn has
     * already been released the outcome is success; otherwise revert to
     * POSTED for a later retry. */
    rbipc_waitfree_slot_seq_and_ticket(ring, ticket, &seq, &tmasked);
    if (rbipc_waitfree_turn_diff(seq, released_target, ring->is_packed) >= 0) {
        atomic_store_explicit(&help->helper_pid, (uint32_t)ring->cached_pid,
                              memory_order_relaxed);
        rbipc_waitfree_help_finish(help, RBIPC_HELP_COMPLETED);
    } else {
        rbipc_waitfree_help_finish(help, RBIPC_HELP_POSTED);
    }
}

/**
 * @brief Actively scans cooperative helper slots to assist stalled concurrent
 * peers.
 */
void rbipc_waitfree_cooperative_help(rbipc_ring_t *ring) {
    if (RBIPC_UNLIKELY(!ring || !ring->help_slots || !ring->slots)) {
        return;
    }
    /* Nikolaev & Ravindran (SPAA 2022) wCQ fast-path skip: avoid scanning all
     * 64 help-slot cache lines when no peer has an active help request, using
     * the dedicated ABI v3 hdr->active_help_requests counter. */
    if (RBIPC_LIKELY(atomic_load_explicit(&ring->hdr->active_help_requests,
                                          memory_order_acquire) == 0U)) {
        return;
    }

    static RBIPC_THREAD_LOCAL bool s_in_cooperative_help = false;
    if (RBIPC_UNLIKELY(s_in_cooperative_help)) {
        return;
    }
    s_in_cooperative_help = true;

    for (uint32_t i = 0; i < RBIPC_HELP_MAX_PEERS; ++i) {
        rbipc_help_slot_t *help = &ring->help_slots[i];
        uint32_t state =
            atomic_load_explicit(&help->state, memory_order_acquire);
        /* In steady-state operation, help requests are exceptionally rare
         * (<0.01% of turns). Partitions the cooperative assistance dispatch
         * out-of-line. */
        if (RBIPC_LIKELY(state != RBIPC_HELP_POSTED)) {
            continue;
        }

        uint32_t expected_posted = RBIPC_HELP_POSTED;
        if (RBIPC_UNLIKELY(!atomic_compare_exchange_strong_explicit(
                &help->state, &expected_posted, RBIPC_HELP_IN_PROGRESS,
                memory_order_acq_rel, memory_order_acquire))) {
            continue;
        }

        /* Won claim on this helper request; load the descriptor under the
         * generation guard. A reclaim between our POSTED observation and
         * this CAS (poster self-resolved and retired, stale-slot
         * normalization fired, a newer poster re-published the slot)
         * invalidates the descriptor for this claim. */
        uint64_t gen = atomic_load_explicit(&help->gen, memory_order_relaxed);
        uint32_t op = atomic_load_explicit(&help->op, memory_order_relaxed);
        uint64_t ticket =
            atomic_load_explicit(&help->ticket, memory_order_relaxed);
        if (RBIPC_UNLIKELY(!rbipc_waitfree_claim_is_current(help, gen))) {
            continue; /* Reclaimed mid-claim: the slot is not ours anymore. */
        }

        uint64_t seq = 0, tmasked = 0;
        rbipc_waitfree_slot_seq_and_ticket(ring, ticket, &seq, &tmasked);

        if (op == RBIPC_HELP_OP_WRITE) {
            rbipc_waitfree_help_write(ring, help, gen, ticket, seq, tmasked);
        } else if (op == RBIPC_HELP_OP_READ) {
            rbipc_waitfree_help_read(ring, help, gen, seq, tmasked);
        } else if (op == RBIPC_HELP_OP_READ_RELEASE) {
            rbipc_waitfree_help_read_release(ring, help, gen, ticket);
        } else {
            rbipc_waitfree_help_finish(help, RBIPC_HELP_IDLE);
        }
    }

    s_in_cooperative_help = false;
}

/**
 * @brief Bounded wait while a concurrent helper holds RBIPC_HELP_IN_PROGRESS.
 * @return RBIPC_OK if helper reached COMPLETED (and resets slot to IDLE),
 *         RBIPC_ERR_TIMEOUT otherwise (leaving slot untouched if helper is
 *         still IN_PROGRESS).
 */
static int rbipc_waitfree_await_helper(rbipc_help_slot_t *help) {
    const uint32_t max_spins =
        RBIPC_HELP_MAX_PEERS * RBIPC_HELP_WAIT_ROUNDS_MULT;
    uint32_t st = atomic_load_explicit(&help->state, memory_order_acquire);
    for (uint32_t s = 0; s < max_spins && st == RBIPC_HELP_IN_PROGRESS; ++s) {
        rbipc_cpu_pause();
        st = atomic_load_explicit(&help->state, memory_order_acquire);
    }
    if (st == RBIPC_HELP_COMPLETED) {
        /* CAS reset: a re-publisher may have already normalized and claimed
         * the slot; a blind IDLE store could then clobber its PREPARING
         * state. The turn itself was observed COMPLETED, so the outcome is
         * success either way. */
        uint32_t expected_completed = RBIPC_HELP_COMPLETED;
        (void)atomic_compare_exchange_strong_explicit(
            &help->state, &expected_completed, RBIPC_HELP_IDLE,
            memory_order_acq_rel, memory_order_acquire);
        return RBIPC_OK;
    }
    if (st != RBIPC_HELP_IN_PROGRESS) {
        uint32_t expected = st;
        if (!atomic_compare_exchange_strong_explicit(
                &help->state, &expected, RBIPC_HELP_IDLE, memory_order_acq_rel,
                memory_order_acquire) &&
            expected == RBIPC_HELP_COMPLETED) {
            /* Raced into COMPLETED after the load: CAS the reset so a
             * re-publisher's newer claim is never clobbered. */
            uint32_t expected_completed = RBIPC_HELP_COMPLETED;
            (void)atomic_compare_exchange_strong_explicit(
                &help->state, &expected_completed, RBIPC_HELP_IDLE,
                memory_order_acq_rel, memory_order_acquire);
            return RBIPC_OK;
        }
    }
    return RBIPC_ERR_TIMEOUT;
}

/**
 * @brief Neutralize any pending cooperative WRITE help request for a ticket
 * before an abort mutates the slot (M-d).
 *
 * @details The trusted-unpacked abort encodes poison via a sentinel length
 * stored BEFORE the ownership CAS. If a helper is concurrently completing the
 * same write turn (claimed the request before the abort scanned it), that
 * blind store would corrupt the helper's committed payload length. This
 * routine therefore: (1) cancels every matching POSTED request (a helper can
 * only claim POSTED), and (2) bound-waits for any IN_PROGRESS helper. The
 * poster thread keeps sole responsibility for decrementing
 * hdr->active_help_requests, so cancellation here deliberately does NOT
 * decrement it.
 *
 * @return RBIPC_OK if no helper can commit @p ticket anymore (safe to abort),
 *         RBIPC_ERR_BUSY if a helper is still IN_PROGRESS after the bounded
 *         wait (the caller must not touch the slot; a dead helper's turn is
 *         recovered by the audit engine).
 */
int rbipc_waitfree_cancel_write_help(rbipc_ring_t *ring, uint64_t ticket) {
    if (RBIPC_UNLIKELY(!ring || !ring->help_slots || !ring->hdr)) {
        return RBIPC_OK;
    }
    /* wCQ fast path: no active requests anywhere means nothing to cancel. */
    if (RBIPC_LIKELY(atomic_load_explicit(&ring->hdr->active_help_requests,
                                          memory_order_acquire) == 0U)) {
        return RBIPC_OK;
    }
    for (uint32_t i = 0; i < RBIPC_HELP_MAX_PEERS; ++i) {
        rbipc_help_slot_t *help = &ring->help_slots[i];
        uint32_t st = atomic_load_explicit(&help->state, memory_order_acquire);
        if (st == RBIPC_HELP_IDLE) {
            continue;
        }
        if (atomic_load_explicit(&help->op, memory_order_relaxed) !=
            RBIPC_HELP_OP_WRITE) {
            continue;
        }
        if (atomic_load_explicit(&help->ticket, memory_order_relaxed) !=
            ticket) {
            continue;
        }
        if (st == RBIPC_HELP_POSTED) {
            uint32_t expected = RBIPC_HELP_POSTED;
            if (atomic_compare_exchange_strong_explicit(
                    &help->state, &expected, RBIPC_HELP_IDLE,
                    memory_order_acq_rel, memory_order_acquire)) {
                /* Cancelled before any helper claimed it. The poster still
                 * resolves its own wait loop and decrements the counter. */
                continue;
            }
            st = expected; /* Lost the race: helper claimed it. */
        }
        if (st == RBIPC_HELP_IN_PROGRESS) {
            /* A helper is mid-commit for this exact turn; wait for it to
             * finish so the abort's ownership CAS can arbitrate cleanly. */
            if (rbipc_waitfree_await_helper(help) != RBIPC_OK) {
                return RBIPC_ERR_BUSY;
            }
        }
    }
    return RBIPC_OK;
}

/**
 * @brief Reads the current commit state of a slot turn (poster-vs-helper
 *        commit arbitration).
 */
static uint32_t rbipc_waitfree_slot_state(const rbipc_ring_t *ring,
                                          uint64_t ticket) {
    uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
    if (ring->is_packed) {
        uint64_t raw = atomic_load_explicit(rbipc_ring_seq_ptr(ring, idx),
                                            memory_order_acquire);
        return rbipc_slot_unpack_state(raw);
    }
    rbipc_slot_t *slot = &RBIPC_SLOTS(ring)[idx];
    return atomic_load_explicit(&slot->state, memory_order_acquire);
}

/**
 * @brief Turn-resolution arbitration for a lost poster-vs-helper commit race.
 *
 * @details A preempted poster whose own commit lost the state CAS to a
 *          helper cannot decide from the lifecycle state alone: by the time
 *          the poster re-checks, the consumer may already have consumed AND
 *          released the helper-committed turn (slot recycled to EMPTY with
 *          the sequence advanced by the ring capacity). Treating that as
 *          RBIPC_ERR_BUSY makes the caller re-reserve and DUPLICATE the
 *          message (observed as write_ticket == total_msgs + 1 with
 *          read_ticket == total_msgs). The arbitration is therefore
 *          two-condition: state COMMITTED (helper mid-commit or committed)
 *          resolves the turn, and on a non-poisoned slot any sequence
 *          advance past our ticket (commit visible, possibly already
 *          consumed and released) resolves it too. Only POISONED
 *          (skip-marked by the audit engine, which publishes the state word
 *          before the sequence advance) justifies abandoning the turn and
 *          re-reserving.
 *
 * @return true when the turn was resolved successfully elsewhere (commit
 *         landed, possibly already consumed and released); false when the
 *         turn is still pending or was poisoned/stolen.
 */
static bool rbipc_waitfree_turn_completed_elsewhere(const rbipc_ring_t *ring,
                                                    uint64_t ticket) {
    uint64_t seq = 0, tmasked = 0;
    rbipc_waitfree_slot_seq_and_ticket(ring, ticket, &seq, &tmasked);
    uint32_t st = rbipc_waitfree_slot_state(ring, ticket);
    if (st == RBIPC_SLOT_COMMITTED) {
        /* A helper won the state CAS and is mid-commit (sequence not yet
         * advanced) or has committed: the turn is delivered. */
        return true;
    }
    if (st == RBIPC_SLOT_POISONED) {
        /* Skip-marked turn: the caller re-reserves, matching the
         * non-helped poison path. */
        return false;
    }
    /* COMMITTED may already be gone: the consumer may have consumed AND
     * released the helper-committed turn (slot recycled to EMPTY, sequence
     * advanced by the ring capacity). Any sequence advance past our ticket
     * on a non-poisoned slot means the turn left our hands delivered. */
    return rbipc_waitfree_turn_diff(seq, tmasked, ring->is_packed) > 0;
}

/**
 * @brief Claims a help slot and publishes an operation descriptor (v3.1
 *        production post side).
 *
 * @details Probes the table once for an IDLE slot; a second pass additionally
 *          normalizes stale terminal states before retrying: COMPLETED slots
 *          (helper finished, poster died before retiring) and IN_PROGRESS
 *          slots whose target turn is already resolved (advanced past the
 *          ticket for WRITE — committed, skipped or poisoned; released for
 *          READ_RELEASE) can no longer be legitimately mid-help. IN_PROGRESS
 *          slots whose turn is still pending belong to an active poster or
 *          helper and are never stolen.
 *
 * @return The claimed slot, or nullptr when the table is saturated.
 */
static rbipc_help_slot_t *rbipc_waitfree_publish_request(rbipc_ring_t *ring,
                                                         uint64_t ticket,
                                                         uint32_t op,
                                                         uint32_t len) {
    uint32_t start_idx = (ring->help_slot_index < RBIPC_HELP_MAX_PEERS)
                             ? ring->help_slot_index
                             : 0U;
    for (uint32_t pass = 0; pass < 2; ++pass) {
        for (uint32_t probe = 0; probe < RBIPC_HELP_MAX_PEERS; ++probe) {
            uint32_t idx = (start_idx + probe) % RBIPC_HELP_MAX_PEERS;
            rbipc_help_slot_t *help = &ring->help_slots[idx];
            uint32_t expected_idle = RBIPC_HELP_IDLE;
            if (atomic_compare_exchange_strong_explicit(
                    &help->state, &expected_idle, RBIPC_HELP_PREPARING,
                    memory_order_acq_rel, memory_order_relaxed)) {
                /* Generation bump before the descriptor stores: every claim
                 * invalidates any in-flight stale claim's descriptor view
                 * (see rbipc_waitfree_claim_is_current). Ordered before the
                 * POSTED release store, so helpers acquiring the claim CAS
                 * observe it. */
                atomic_fetch_add_explicit(&help->gen, 1U, memory_order_relaxed);
                atomic_store_explicit(&help->owner_pid,
                                      (uint32_t)ring->cached_pid,
                                      memory_order_relaxed);
                atomic_store_explicit(&help->ticket, ticket,
                                      memory_order_relaxed);
                atomic_store_explicit(&help->op, op, memory_order_relaxed);
                atomic_store_explicit(&help->payload_len, len,
                                      memory_order_relaxed);
                return help;
            }
            if (pass == 0) {
                continue;
            }
            uint32_t st =
                atomic_load_explicit(&help->state, memory_order_acquire);
            if (st == RBIPC_HELP_COMPLETED) {
                uint32_t expected_completed = RBIPC_HELP_COMPLETED;
                (void)atomic_compare_exchange_strong_explicit(
                    &help->state, &expected_completed, RBIPC_HELP_IDLE,
                    memory_order_acq_rel, memory_order_relaxed);
            } else if (st == RBIPC_HELP_IN_PROGRESS) {
                uint32_t help_op =
                    atomic_load_explicit(&help->op, memory_order_relaxed);
                uint64_t help_ticket =
                    atomic_load_explicit(&help->ticket, memory_order_relaxed);
                uint64_t seq = 0, tmasked = 0;
                rbipc_waitfree_slot_seq_and_ticket(ring, help_ticket, &seq,
                                                   &tmasked);
                bool stale;
                if (help_op == RBIPC_HELP_OP_READ_RELEASE) {
                    uint64_t released_target =
                        ring->is_packed
                            ? ((tmasked + (uint64_t)ring->cached_capacity) &
                               RBIPC_PACKED_SEQ_TURN_MASK)
                            : (tmasked + (uint64_t)ring->cached_capacity);
                    stale = rbipc_waitfree_turn_diff(seq, released_target,
                                                     ring->is_packed) >= 0;
                } else {
                    stale = rbipc_waitfree_turn_diff(seq, tmasked,
                                                     ring->is_packed) > 0;
                }
                if (stale) {
                    uint32_t expected_inprogress = RBIPC_HELP_IN_PROGRESS;
                    (void)atomic_compare_exchange_strong_explicit(
                        &help->state, &expected_inprogress, RBIPC_HELP_IDLE,
                        memory_order_acq_rel, memory_order_relaxed);
                }
            }
        }
    }
    return nullptr;
}

/**
 * @brief Poster-side retirement of its own help request.
 *
 * @details The poster owns the hdr->active_help_requests decrement for its
 *          request (see rbipc_waitfree_cancel_write_help). Retires the post
 *          without disturbing an IN_PROGRESS helper beyond a bounded wait:
 *          if the helper is still mid-help after the bound, the slot is left
 *          in IN_PROGRESS and is reclaimed later by the stale-slot
 *          normalization of rbipc_waitfree_publish_request() — legitimate,
 *          because by the time the poster retires, its own turn is already
 *          resolved (self-commit, self-release, or poison-skipped).
 */
void rbipc_waitfree_retire_request(rbipc_ring_t *ring,
                                   rbipc_help_slot_t *help) {
    if (RBIPC_UNLIKELY(!ring || !help)) {
        return;
    }
    uint32_t expected = RBIPC_HELP_POSTED;
    if (atomic_compare_exchange_strong_explicit(
            &help->state, &expected, RBIPC_HELP_IDLE, memory_order_acq_rel,
            memory_order_acquire)) {
        rbipc_waitfree_dec_active_help(ring);
        return;
    }
    const uint32_t max_spins =
        RBIPC_HELP_MAX_PEERS * RBIPC_HELP_WAIT_ROUNDS_MULT;
    uint32_t st = expected;
    for (uint32_t s = 0; s < max_spins; ++s) {
        if (st == RBIPC_HELP_COMPLETED) {
            /* CAS reset: the helper marked the request completed; a
             * re-publisher may have normalized and re-claimed the slot in
             * the meantime, and its PREPARING state must never be
             * clobbered. The turn is resolved either way. */
            uint32_t expected_completed = RBIPC_HELP_COMPLETED;
            (void)atomic_compare_exchange_strong_explicit(
                &help->state, &expected_completed, RBIPC_HELP_IDLE,
                memory_order_acq_rel, memory_order_acquire);
            rbipc_waitfree_dec_active_help(ring);
            return;
        }
        if (st == RBIPC_HELP_IDLE) {
            rbipc_waitfree_dec_active_help(ring);
            return;
        }
        rbipc_cpu_pause();
        st = atomic_load_explicit(&help->state, memory_order_acquire);
    }
    /* Helper still IN_PROGRESS after the bounded wait: leave the slot for
     * stale-state normalization. */
    rbipc_waitfree_dec_active_help(ring);
}

/**
 * @brief Test/protocol primitive: stage the payload and announce a WRITE turn
 *        without attempting the commit (simulates a producer preempted
 *        between posting and committing).
 */
rbipc_help_slot_t *rbipc_waitfree_write_post(rbipc_ring_t *ring,
                                             uint64_t ticket, const void *buf,
                                             uint32_t len) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr || !ring->help_slots ||
                       !ring->slots || (!buf && len > 0))) {
        return nullptr;
    }
    if (RBIPC_UNLIKELY(len > ring->cached_slot_size ||
                       (ring->is_packed && len > RBIPC_PACKED_MAX_LEN))) {
        return nullptr;
    }

    if (len > 0) {
        uint64_t seq = 0, tmasked = 0;
        rbipc_waitfree_slot_seq_and_ticket(ring, ticket, &seq, &tmasked);
        if (seq != tmasked) {
            return nullptr; /* slot not vacant: cannot stage */
        }
        char *slot_payload = (char *)rbipc_io_calc_slot_ptr(ring, ticket);
        RBIPC_MPK_WRITE_SCOPE (ring) {
            memcpy(slot_payload, buf, len);
        }
    }

    rbipc_help_slot_t *help =
        rbipc_waitfree_publish_request(ring, ticket, RBIPC_HELP_OP_WRITE, len);
    if (RBIPC_UNLIKELY(!help)) {
        return nullptr;
    }
    atomic_fetch_add_explicit(&ring->hdr->active_help_requests, 1U,
                              memory_order_release);
    if (RBIPC_UNLIKELY(ring->is_cxl)) {
        rbipc_clwb(&ring->hdr->active_help_requests);
        rbipc_clwb_fence();
    }
    atomic_store_explicit(&help->state, RBIPC_HELP_POSTED,
                          memory_order_release);
    return help;
}

/**
 * @brief Production WAIT_FREE write commit (v3.1 wCQ wire-up, ROADMAP 20.6).
 *
 * @details Stage → announce → self-commit → retire. A peer that observes the
 *          announcement (the scan is armed at every blocking slow path)
 *          completes the commit if this producer is preempted between the
 *          reservation and the commit; the slot state/sequence CAS
 *          arbitrates poster vs helper vs poisoner.
 */
int rbipc_waitfree_write_commit_help(rbipc_ring_t *ring, uint64_t ticket,
                                     const void *buf, uint32_t len) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr || !ring->help_slots ||
                       !ring->slots || (!buf && len > 0))) {
        return RBIPC_ERR_INVAL;
    }
    if (RBIPC_UNLIKELY(len > ring->cached_slot_size ||
                       (ring->is_packed && len > RBIPC_PACKED_MAX_LEN))) {
        return RBIPC_ERR_INVAL;
    }

    rbipc_help_slot_t *help = rbipc_waitfree_write_post(ring, ticket, buf, len);
    if (RBIPC_UNLIKELY(!help)) {
        /* Help table saturated (or slot not vacant): the write stays correct
         * without helping (fail-open); only the O(P) bound is unavailable
         * for this turn. */
        return rbipc_commit_write(ring, ticket, len);
    }

    int rc = rbipc_commit_write_nohelp(ring, ticket, len);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        /* Distinguish a helper that won the commit race (turn resolved —
         * success, even if the consumer already consumed and released the
         * slot) from a poisoner that won (turn skipped — the caller
         * re-reserves, matching the non-helped path). */
        if (rbipc_waitfree_turn_completed_elsewhere(ring, ticket)) {
            rc = RBIPC_OK;
        }
    }
    rbipc_waitfree_retire_request(ring, help);
    return rc;
}

/**
 * @brief Test/protocol primitive: announce a READ_RELEASE turn (simulates a
 *        consumer preempted between its payload copy and the release). The
 *        caller MUST already have copied the payload out of the slot.
 */
rbipc_help_slot_t *rbipc_waitfree_read_post(rbipc_ring_t *ring,
                                            uint64_t ticket) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr || !ring->help_slots)) {
        return nullptr;
    }

    rbipc_help_slot_t *help = rbipc_waitfree_publish_request(
        ring, ticket, RBIPC_HELP_OP_READ_RELEASE, 0);
    if (RBIPC_UNLIKELY(!help)) {
        return nullptr;
    }

    atomic_fetch_add_explicit(&ring->hdr->active_help_requests, 1U,
                              memory_order_release);
    if (RBIPC_UNLIKELY(ring->is_cxl)) {
        rbipc_clwb(&ring->hdr->active_help_requests);
        rbipc_clwb_fence();
    }
    atomic_store_explicit(&help->state, RBIPC_HELP_POSTED,
                          memory_order_release);
    return help;
}

/**
 * @brief Production WAIT_FREE read release (v3.1 wCQ wire-up, ROADMAP 20.6).
 *
 * @details Announce → self-release → retire. The caller MUST have completed
 *          its payload copy: a POSTED READ_RELEASE request implies the data
 *          has been consumed, so a helper can safely perform the release on
 *          the poster's behalf.
 */
int rbipc_waitfree_read_release_help(rbipc_ring_t *ring, uint64_t ticket) {
    rbipc_help_slot_t *help = rbipc_waitfree_read_post(ring, ticket);
    if (RBIPC_UNLIKELY(!help)) {
        /* Help table saturated: fail-open to the plain release. */
        return rbipc_read_release(ring, ticket);
    }

    int rc = rbipc_read_release(ring, ticket);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        /* Lost the release race to a helper. Shapes: (a) the turn is
         * already released — resolved by the released-target mapping below;
         * (b) a helper won the vacate claim CAS and is mid-flight between
         * the state CAS and the sequence advance (the sequence still reads
         * ticket + 1). The claim winner completes the release
         * unconditionally (no early exit exists between its vacate claim
         * and its sequence CAS), so bound-wait for the advance; if the
         * winner stays preempted past the bound, the release is still
         * provably in flight on this poster's behalf — the payload is
         * consumed and read_ticket was advanced at acquisition — so the
         * operation reports success rather than a lossy RBIPC_ERR_TIMEOUT
         * (wait-free handoff: the helper finishes the release; producers
         * stall only until a helper thread renders the assistance, and
         * every backoff path runs cooperative help). */
        uint64_t seq = 0, tmasked = 0;
        rbipc_waitfree_slot_seq_and_ticket(ring, ticket, &seq, &tmasked);
        if (RBIPC_UNLIKELY(seq == tmasked + 1ULL)) {
            const uint32_t max_spins =
                64U * (uint32_t)RBIPC_HELP_WAIT_ROUNDS_MULT;
            for (uint32_t s = 0; s < max_spins && seq == tmasked + 1ULL; ++s) {
                rbipc_cpu_pause();
                rbipc_waitfree_slot_seq_and_ticket(ring, ticket, &seq,
                                                   &tmasked);
            }
        }
        uint64_t released_target =
            ring->is_packed ? ((tmasked + (uint64_t)ring->cached_capacity) &
                               RBIPC_PACKED_SEQ_TURN_MASK)
                            : (tmasked + (uint64_t)ring->cached_capacity);
        if (rbipc_waitfree_turn_diff(seq, released_target, ring->is_packed) >=
                0 ||
            seq == tmasked + 1ULL) {
            /* Shape (a): the turn is already released (sequence advanced to
             * the released-target turn or beyond). Shape (b): the sequence
             * still reads ticket + 1 — the claim winner holds the vacate
             * claim and is mid-flight between its state CAS and its
             * sequence advance (bound expired); the release is provably in
             * flight on this poster's behalf — the payload is consumed and
             * read_ticket was advanced at acquisition — so the operation
             * reports success rather than a lossy RBIPC_ERR_TIMEOUT
             * (wait-free handoff: the helper finishes the release;
             * producers stall only until a helper thread renders the
             * assistance, and every backoff path runs cooperative help). */
            rc = RBIPC_OK;
        }
    }
    rbipc_waitfree_retire_request(ring, help);
    return rc;
}

/**
 * @brief Publishes an operation to the cooperative slow path and awaits bounded
 * completion.
 */
int rbipc_waitfree_post_and_wait(rbipc_ring_t *ring, uint64_t ticket,
                                 uint32_t op, const void *buf, size_t len,
                                 uint64_t timeout_ns) {
    if (RBIPC_UNLIKELY(!ring || !ring->help_slots || !ring->slots)) {
        return RBIPC_ERR_INVAL;
    }
    if (RBIPC_UNLIKELY(len > ring->cached_slot_size)) {
        return RBIPC_ERR_INVAL;
    }

    char *slot_payload = (char *)rbipc_io_calc_slot_ptr(ring, ticket);

    /* We must NOT write into slot_payload unless this ticket's slot is still
     * pending (otherwise we would overwrite an in-flight consumer's payload
     * or a recycled slot). Verified for every staged WRITE length under the
     * unified staging contract (v3.1). */
    if (op == RBIPC_HELP_OP_WRITE && buf && len > 0) {
        uint64_t seq = 0, tmasked = 0;
        rbipc_waitfree_slot_seq_and_ticket(ring, ticket, &seq, &tmasked);
        if (seq != tmasked) {
            return RBIPC_ERR_BUSY;
        }
    }

    /* Atomically claim an IDLE help slot so multiple threads sharing one
     * rbipc_ring_t handle never collide on the same help_slots entry. */
    uint32_t start_idx = (ring->help_slot_index < RBIPC_HELP_MAX_PEERS)
                             ? ring->help_slot_index
                             : 0U;
    rbipc_help_slot_t *help = nullptr;
    for (uint32_t probe = 0; probe < RBIPC_HELP_MAX_PEERS; ++probe) {
        uint32_t idx = (start_idx + probe) % RBIPC_HELP_MAX_PEERS;
        uint32_t expected_idle = RBIPC_HELP_IDLE;
        if (atomic_compare_exchange_strong_explicit(
                &ring->help_slots[idx].state, &expected_idle,
                RBIPC_HELP_PREPARING, memory_order_acq_rel,
                memory_order_relaxed)) {
            /* Generation bump: same ABA guard as
             * rbipc_waitfree_publish_request(). */
            atomic_fetch_add_explicit(&ring->help_slots[idx].gen, 1U,
                                      memory_order_relaxed);
            help = &ring->help_slots[idx];
            break;
        }
    }
    if (RBIPC_UNLIKELY(!help)) {
        return RBIPC_ERR_BUSY;
    }

    atomic_store_explicit(&help->owner_pid, (uint32_t)ring->cached_pid,
                          memory_order_relaxed);
    atomic_store_explicit(&help->ticket, ticket, memory_order_relaxed);
    atomic_store_explicit(&help->op, op, memory_order_relaxed);
    atomic_store_explicit(&help->payload_len, (uint32_t)len,
                          memory_order_relaxed);

    if (op == RBIPC_HELP_OP_WRITE && buf && len > 0) {
        /* Verified vacant above. Unified staging contract (v3.1): the
         * payload always lives in the ring slot buffer once the descriptor
         * is POSTED, so the helper commits without a staging copy;
         * inline_staging is no longer part of the protocol (the field
         * remains reserved ABI v3 geometry). */
        RBIPC_MPK_WRITE_SCOPE (ring) {
            memcpy(slot_payload, buf, len);
        }
    }

    atomic_fetch_add_explicit(&ring->hdr->active_help_requests, 1U,
                              memory_order_release);
    if (RBIPC_UNLIKELY(ring->is_cxl)) {
        rbipc_clwb(&ring->hdr->active_help_requests);
        rbipc_clwb_fence();
    }
    atomic_store_explicit(&help->state, RBIPC_HELP_POSTED,
                          memory_order_release);

    uint64_t start_time = 0;
    if (timeout_ns != UINT64_MAX) {
        start_time = rbipc_clock_monotonic_ns();
    }

    /* Bounded cooperative wait loop */
    for (uint32_t round = 0;
         round < (RBIPC_HELP_MAX_PEERS * RBIPC_HELP_WAIT_ROUNDS_MULT);
         ++round) {
        uint32_t st = atomic_load_explicit(&help->state, memory_order_acquire);
        if (st == RBIPC_HELP_COMPLETED) {
            uint32_t expected_completed = RBIPC_HELP_COMPLETED;
            if (atomic_compare_exchange_strong_explicit(
                    &help->state, &expected_completed, RBIPC_HELP_IDLE,
                    memory_order_acq_rel, memory_order_acquire)) {
                rbipc_waitfree_dec_active_help(ring);
                return RBIPC_OK;
            }
            continue; /* Lost the reset to a concurrent re-publisher. */
        }

        /* While waiting, render assistance to concurrent peers */
        rbipc_waitfree_cooperative_help(ring);
        rbipc_cpu_pause();

        if (timeout_ns != UINT64_MAX) {
            uint64_t elapsed = rbipc_clock_monotonic_ns() - start_time;
            if (elapsed >= timeout_ns) {
                /* Attempt cancellation */
                uint32_t expected = RBIPC_HELP_POSTED;
                if (atomic_compare_exchange_strong_explicit(
                        &help->state, &expected, RBIPC_HELP_IDLE,
                        memory_order_acq_rel, memory_order_acquire)) {
                    rbipc_waitfree_dec_active_help(ring);
                    return RBIPC_ERR_TIMEOUT;
                }
                int await_rc = rbipc_waitfree_await_helper(help);
                rbipc_waitfree_dec_active_help(ring);
                return await_rc;
            }
        }
    }

    /* Direct resolution: peers were quiescent. Claim request to prevent helper
     * race */
    uint32_t expected_posted = RBIPC_HELP_POSTED;
    if (atomic_compare_exchange_strong_explicit(
            &help->state, &expected_posted, RBIPC_HELP_IN_PROGRESS,
            memory_order_acq_rel, memory_order_acquire)) {
        uint64_t seq = 0, tmasked = 0;
        rbipc_waitfree_slot_seq_and_ticket(ring, ticket, &seq, &tmasked);
        int rc = RBIPC_ERR_TIMEOUT;
        if (op == RBIPC_HELP_OP_WRITE) {
            int64_t diff =
                rbipc_waitfree_turn_diff(seq, tmasked, ring->is_packed);
            if (diff == 0) {
                if (buf && len > 0) {
                    RBIPC_MPK_WRITE_SCOPE (ring) {
                        memcpy(slot_payload, buf, len);
                    }
                }
                rc = rbipc_commit_write_nohelp(ring, ticket, (uint32_t)len);
            } else if (diff > 0) {
                rc = RBIPC_OK;
            }
        } else if (op == RBIPC_HELP_OP_READ) {
            uint64_t ready_target =
                ring->is_packed
                    ? ((tmasked + 1ULL) & RBIPC_PACKED_SEQ_TURN_MASK)
                    : (tmasked + 1ULL);
            if (rbipc_waitfree_turn_diff(seq, ready_target, ring->is_packed) >=
                0) {
                rc = RBIPC_OK;
            }
        }
        uint32_t expected_inprogress = RBIPC_HELP_IN_PROGRESS;
        (void)atomic_compare_exchange_strong_explicit(
            &help->state, &expected_inprogress, RBIPC_HELP_IDLE,
            memory_order_acq_rel, memory_order_acquire);
        rbipc_waitfree_dec_active_help(ring);
        return rc;
    }

    /* A helper claimed the request while we exited the loop; bound-wait for
     * completion */
    int await_rc = rbipc_waitfree_await_helper(help);
    rbipc_waitfree_dec_active_help(ring);
    return await_rc;
}
