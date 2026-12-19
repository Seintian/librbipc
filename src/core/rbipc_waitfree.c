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
        atomic_init(&table[i].payload_offset, 0);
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
 * @brief Perform cooperative assistance for a claimed WRITE help request.
 * @details Copies the staged payload into the ring slot and commits the write
 *          once the preceding turn has arrived; otherwise reverts to POSTED so
 *          the next scan cycle retries.
 */
static void rbipc_waitfree_help_write(rbipc_ring_t *ring,
                                      rbipc_help_slot_t *help, uint64_t ticket,
                                      uint64_t seq, uint64_t tmasked) {
    int64_t diff = rbipc_waitfree_turn_diff(seq, tmasked, ring->is_packed);
    if (diff == 0) {
        uint32_t len =
            atomic_load_explicit(&help->payload_len, memory_order_relaxed);
        if (RBIPC_UNLIKELY(len > ring->cached_slot_size)) {
            atomic_store_explicit(&help->state, RBIPC_HELP_IDLE,
                                  memory_order_release);
            return;
        }
        char *slot_payload = (char *)rbipc_io_calc_slot_ptr(ring, ticket);
        if (len > 0 && len <= sizeof(help->inline_staging)) {
            RBIPC_MPK_WRITE_SCOPE (ring) {
                memcpy(slot_payload, help->inline_staging, len);
            }
        }
        int c_rc = rbipc_commit_write_nohelp(ring, ticket, len);
        if (RBIPC_LIKELY(c_rc == RBIPC_OK)) {
            atomic_store_explicit(&help->helper_pid, (uint32_t)ring->cached_pid,
                                  memory_order_relaxed);
            atomic_store_explicit(&help->state, RBIPC_HELP_COMPLETED,
                                  memory_order_release);
        } else {
            /* Commit failed (e.g. invalid length); release help slot so the
             * poster does not observe false completion. */
            atomic_store_explicit(&help->state, RBIPC_HELP_IDLE,
                                  memory_order_release);
        }
    } else if (diff > 0) {
        /* Already advanced by another peer or owner */
        atomic_store_explicit(&help->state, RBIPC_HELP_COMPLETED,
                              memory_order_release);
    } else {
        /* Preceding turn not yet arrived; revert to POSTED so next cycle
         * retries */
        atomic_store_explicit(&help->state, RBIPC_HELP_POSTED,
                              memory_order_release);
    }
}

/**
 * @brief Perform cooperative assistance for a claimed READ help request.
 * @details Marks the request COMPLETED once the slot has advanced to or past
 *          the target ready turn; otherwise reverts to POSTED for a later
 *          retry.
 */
static void rbipc_waitfree_help_read(rbipc_ring_t *ring,
                                     rbipc_help_slot_t *help, uint64_t seq,
                                     uint64_t tmasked) {
    uint64_t ready_target =
        ring->is_packed ? ((tmasked + 1ULL) & RBIPC_PACKED_SEQ_TURN_MASK)
                        : (tmasked + 1ULL);
    if (rbipc_waitfree_turn_diff(seq, ready_target, ring->is_packed) >= 0) {
        atomic_store_explicit(&help->helper_pid, (uint32_t)ring->cached_pid,
                              memory_order_relaxed);
        atomic_store_explicit(&help->state, RBIPC_HELP_COMPLETED,
                              memory_order_release);
    } else {
        atomic_store_explicit(&help->state, RBIPC_HELP_POSTED,
                              memory_order_release);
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

        /* Won claim on this helper request; perform cooperative assistance */
        uint32_t op = atomic_load_explicit(&help->op, memory_order_relaxed);
        uint64_t ticket =
            atomic_load_explicit(&help->ticket, memory_order_relaxed);

        uint64_t seq = 0, tmasked = 0;
        rbipc_waitfree_slot_seq_and_ticket(ring, ticket, &seq, &tmasked);

        if (op == RBIPC_HELP_OP_WRITE) {
            rbipc_waitfree_help_write(ring, help, ticket, seq, tmasked);
        } else if (op == RBIPC_HELP_OP_READ) {
            rbipc_waitfree_help_read(ring, help, seq, tmasked);
        } else {
            atomic_store_explicit(&help->state, RBIPC_HELP_IDLE,
                                  memory_order_release);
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
        atomic_store_explicit(&help->state, RBIPC_HELP_IDLE,
                              memory_order_release);
        return RBIPC_OK;
    }
    if (st != RBIPC_HELP_IN_PROGRESS) {
        uint32_t expected = st;
        if (!atomic_compare_exchange_strong_explicit(
                &help->state, &expected, RBIPC_HELP_IDLE, memory_order_acq_rel,
                memory_order_acquire) &&
            expected == RBIPC_HELP_COMPLETED) {
            atomic_store_explicit(&help->state, RBIPC_HELP_IDLE,
                                  memory_order_release);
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

    /* For writes larger than inline_staging, we must NOT write into
     * slot_payload unless this ticket's slot is already vacant (otherwise we
     * would overwrite an in-flight consumer's payload). */
    if (op == RBIPC_HELP_OP_WRITE && buf &&
        len > sizeof(((rbipc_help_slot_t *)0)->inline_staging)) {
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
        if (len <= sizeof(help->inline_staging)) {
            memcpy(help->inline_staging, buf, len);
        } else {
            /* Verified vacant above; safe to stage directly in slot buffer. */
            RBIPC_MPK_WRITE_SCOPE (ring) {
                memcpy(slot_payload, buf, len);
            }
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
            atomic_store_explicit(&help->state, RBIPC_HELP_IDLE,
                                  memory_order_release);
            rbipc_waitfree_dec_active_help(ring);
            return RBIPC_OK;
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
        atomic_store_explicit(&help->state, RBIPC_HELP_IDLE,
                              memory_order_release);
        rbipc_waitfree_dec_active_help(ring);
        return rc;
    }

    /* A helper claimed the request while we exited the loop; bound-wait for
     * completion */
    int await_rc = rbipc_waitfree_await_helper(help);
    rbipc_waitfree_dec_active_help(ring);
    return await_rc;
}
