/**
 * @file rbipc_io.c
 * @brief Lock-free, wait-free single-slot ring buffer I/O pipeline
 * implementation.
 *
 * @details Implements single-slot zero-copy write reservation, atomic
 * publication, read acquisition, and slot reclamation. Coordinates
 * synchronization via cache-line isolated sequence state machines and adaptive
 * futex backoff.
 *
 * References:
 * - Dmitry Vyukov (2010), "Bounded MPMC Queue", 1024cores.
 * - Ulrich Drepper (2007), "What Every Programmer Should Know About Memory".
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc_io.h"
#include "rbipc_audit.h"
#include "rbipc_futex.h"
#include "rbipc_internal.h"
#include "rbipc_predicate.h"
#include "rbipc_reactor.h"
#include "rbipc_slot.h"
#include "rbipc_sync.h"
#include "rbipc_waitfree.h"
#include "rbipc_mpk.h"
#include "rbipc_cxl.h"

#include <string.h>

/* ============================================================================
 * Internal Fast-Path Ticket and Reservation Helpers
 * ============================================================================
 */

/**
 * @brief Finalize single-slot write reservation and populate return pointers.
 */
RBIPC_INLINE int rbipc_io_complete_write_reservation(
    rbipc_ring_t *RBIPC_RESTRICT ring, rbipc_slot_t *RBIPC_RESTRICT slot,
    uint64_t t, void **RBIPC_RESTRICT out_buf,
    uint64_t *RBIPC_RESTRICT ticket) {
    if (RBIPC_LIKELY(!ring->is_trusted)) {
        /* CAS EMPTY->RESERVED: if the ticket-hole healer stole this turn
         * while this producer was preempted between the write-ticket FAA and
         * this mark, the CAS fails, the slot stays POISONED (sequence already
         * advanced, consumers skip the turn) and the caller retries with a
         * fresh ticket instead of publishing over the poison. */
        if (RBIPC_UNLIKELY(!rbipc_slot_mark_reserved(slot, ring->cached_pid))) {
            return RBIPC_ERR_BUSY;
        }
    }
    if (ring->is_isolated) {
        rbipc_mpk_allow_write(ring);
    }
    *out_buf = rbipc_io_calc_slot_ptr(ring, t);
    *ticket = t;
    rbipc_io_prefetch_write_next(ring, t + 1);
    return RBIPC_OK;
}

/**
 * @brief Finalize a successful read acquisition: populate payload pointers and
 * prefetch the next slot.
 */
RBIPC_INLINE void rbipc_io_finish_read(const rbipc_ring_t *ring,
                                       uint64_t ticket, uint32_t len,
                                       const void **out_buf,
                                       uint32_t *out_len) {
    if (RBIPC_UNLIKELY(ring->is_isolated)) {
        rbipc_mpk_allow_read(ring);
    }
    *out_buf = rbipc_io_calc_slot_ptr(ring, ticket);
    *out_len = len;
    rbipc_io_prefetch_read_next(ring, ticket + 1);
}

/**
 * @brief Finalize single-slot read acquisition and extract message payload
 * pointers.
 */
RBIPC_INLINE int rbipc_io_complete_read_acquisition(
    const rbipc_ring_t *RBIPC_RESTRICT ring, rbipc_slot_t *RBIPC_RESTRICT slot,
    uint64_t ticket, uint64_t seq, const void **RBIPC_RESTRICT out_buf,
    uint32_t *RBIPC_RESTRICT out_len, uint64_t *RBIPC_RESTRICT out_ticket) {
    *out_ticket = ticket;

    if (ring->is_trusted) {
        if (ring->is_packed && RBIPC_UNLIKELY(rbipc_slot_unpack_state(seq) ==
                                              RBIPC_SLOT_POISONED)) {
            *out_buf = nullptr;
            *out_len = 0;
            return RBIPC_ERR_POISONED;
        }
        uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
        uint32_t len = ring->is_packed
                           ? rbipc_slot_unpack_len(seq)
                           : atomic_load_explicit(rbipc_ring_len_ptr(ring, idx),
                                                  memory_order_acquire);
        if (RBIPC_UNLIKELY(len > ring->cached_slot_size)) {
            *out_buf = nullptr;
            *out_len = 0;
            return RBIPC_ERR_POISONED;
        }
        /* Consumer lease bookkeeping (M-a): trusted acquires must stamp the
         * lease too, or rbipc_revoke_expired_leases() is a silent no-op on
         * trusted rings. Zero cost when leases are disabled. */
        if (RBIPC_UNLIKELY(atomic_load_explicit(&ring->hdr->lease_timeout_ns,
                                                memory_order_relaxed) > 0)) {
            rbipc_slot_mark_acquired(slot, ring->cached_pid,
                                     rbipc_clock_monotonic_ns());
        }
        rbipc_io_finish_read(ring, ticket, len, out_buf, out_len);
        return RBIPC_OK;
    }

    if (ring->is_packed) {
        uint64_t lease_timeout = atomic_load_explicit(
            &ring->hdr->lease_timeout_ns, memory_order_relaxed);
        uint64_t acq_ts =
            RBIPC_UNLIKELY(lease_timeout > 0) ? rbipc_clock_monotonic_ns() : 0;
        uint32_t len = rbipc_slot_unpack_len(seq);
        if (RBIPC_UNLIKELY(rbipc_slot_unpack_state(seq) ==
                               RBIPC_SLOT_POISONED ||
                           len > ring->cached_slot_size)) {
            rbipc_slot_mark_acquired(slot, ring->cached_pid, acq_ts);
            *out_buf = nullptr;
            *out_len = 0;
            return RBIPC_ERR_POISONED;
        }
        rbipc_slot_mark_acquired(slot, ring->cached_pid, acq_ts);
        rbipc_io_finish_read(ring, ticket, len, out_buf, out_len);
        return RBIPC_OK;
    }

    uint64_t lease_timeout = atomic_load_explicit(&ring->hdr->lease_timeout_ns,
                                                  memory_order_relaxed);
    uint64_t acq_ts =
        RBIPC_UNLIKELY(lease_timeout > 0) ? rbipc_clock_monotonic_ns() : 0;

    /* Release-acquire ordering on slot->sequence guarantees the commit's
     * payload and length are visible once sequence == ticket + 1. The
     * lifecycle state is a separate word: heal a torn release claim (EMPTY
     * at a committed sequence — see rbipc_slot_heal_committed_state())
     * instead of failing the acquisition. */
    uint32_t state = rbipc_slot_heal_committed_state(slot);
    if (RBIPC_LIKELY(rbipc_slot_state_is_committed(state))) {
        uint32_t len = atomic_load_explicit(&slot->len, memory_order_acquire);
        rbipc_slot_mark_acquired(slot, ring->cached_pid, acq_ts);
        if (RBIPC_UNLIKELY(len > ring->cached_slot_size)) {
            *out_buf = nullptr;
            *out_len = 0;
            return RBIPC_ERR_POISONED;
        }
        rbipc_io_finish_read(ring, ticket, len, out_buf, out_len);
        return RBIPC_OK;
    }
    /* POISONED (audit skip-mark) or an unrecognized state: mark the slot
     * acquired and fail visible with RBIPC_ERR_POISONED so the caller
     * releases it instead of leaking the claimed read_ticket. */
    rbipc_slot_mark_acquired(slot, ring->cached_pid, acq_ts);
    *out_buf = nullptr;
    *out_len = 0;
    return RBIPC_ERR_POISONED;
}

typedef struct {
    const rbipc_shm_header_t *hdr;
    const RBIPC_ATOMIC(uint64_t) * seq_ptr;
    uint64_t ticket;
    bool is_packed;
} rbipc_io_slot_pred_ctx_t;

static bool rbipc_io_pred_slot_vacant(void *arg) {
    const rbipc_io_slot_pred_ctx_t *ctx = (const rbipc_io_slot_pred_ctx_t *)arg;
    uint64_t seq = atomic_load_explicit(ctx->seq_ptr, memory_order_acquire);
    return rbipc_slot_is_vacant_any(seq, ctx->ticket, ctx->is_packed) ||
           rbipc_ring_is_shutdown(ctx->hdr);
}

static bool rbipc_io_pred_slot_ready(void *arg) {
    const rbipc_io_slot_pred_ctx_t *ctx = (const rbipc_io_slot_pred_ctx_t *)arg;
    uint64_t seq = atomic_load_explicit(ctx->seq_ptr, memory_order_acquire);
    return rbipc_slot_is_ready_any(seq, ctx->ticket, ctx->is_packed) ||
           rbipc_ring_is_drained_on_shutdown(ctx->hdr, ctx->ticket);
}

/**
 * @brief Executes an inline adaptive user-space spin-wait loop for slot
 *        vacancy without indirect predicate-call overhead.
 */
RBIPC_INLINE bool rbipc_io_spin_wait_vacant(const rbipc_shm_header_t *hdr,
                                            const RBIPC_ATOMIC(uint64_t) *
                                                seq_ptr,
                                            uint64_t ticket, bool is_packed) {
    uint32_t budget = rbipc_sync_spin_count();
    for (uint32_t spin = 0; spin < budget; ++spin) {
        rbipc_cpu_pause();
        uint64_t seq = atomic_load_explicit(seq_ptr, memory_order_acquire);
        if (rbipc_slot_is_vacant_any(seq, ticket, is_packed) ||
            rbipc_ring_is_shutdown(hdr)) {
            return true;
        }
    }
    return false;
}

/**
 * @brief Executes an inline adaptive user-space spin-wait loop for slot
 *        readiness without indirect predicate-call overhead.
 * @return Number of spin iterations executed (1..budget) if ready/shutdown,
 *         or 0 if the spin budget expired without readiness.
 */
RBIPC_INLINE uint32_t rbipc_io_spin_wait_ready(const rbipc_shm_header_t *hdr,
                                               const RBIPC_ATOMIC(uint64_t) *
                                                   seq_ptr,
                                               uint64_t ticket,
                                               bool is_packed) {
    uint32_t budget = rbipc_sync_spin_count();
    for (uint32_t spin = 0; spin < budget; ++spin) {
        rbipc_cpu_pause();
        uint64_t seq = atomic_load_explicit(seq_ptr, memory_order_acquire);
        if (rbipc_slot_is_ready_any(seq, ticket, is_packed) ||
            rbipc_ring_is_shutdown(hdr)) {
            return spin + 1U;
        }
    }
    return 0U;
}

/**
 * @brief Executes hardware-assisted monitor wait (UMONITOR/UMWAIT or WFET).
 */
RBIPC_INLINE bool rbipc_io_hardware_wait(const rbipc_ring_t *ring,
                                         const RBIPC_ATOMIC(uint64_t) * addr,
                                         rbipc_spin_pred_t pred, void *ctx) {
    if (ring && ((rbipc_ring_wait_policy(ring) & RBIPC_WAIT_ADAPTIVE) ||
                 (rbipc_ring_wait_policy(ring) & RBIPC_WAIT_HW_MONITOR))) {
        if (rbipc_cpu_has_waitpkg() || rbipc_cpu_has_wfxt()) {
            bool is_adapt =
                (rbipc_ring_wait_policy(ring) & RBIPC_WAIT_ADAPTIVE) != 0U;
            uint32_t substate = is_adapt ? 1U : 0U;
            uint64_t hw_timeout = is_adapt ? RBIPC_HW_WAIT_ADAPTIVE_TIMEOUT_NS
                                           : RBIPC_HW_WAIT_TIMEOUT_NS;
            return rbipc_sync_hardware_wait_substate(addr, hw_timeout, pred,
                                                     ctx, substate) == RBIPC_OK;
        }
    }
    return false;
}

/**
 * @brief Handle backoff progression and futex suspension when writer encounters
 * full ring.
 */
static int rbipc_io_handle_write_backoff(
    rbipc_ring_t *ring, rbipc_sync_state_t *RBIPC_RESTRICT sync_state,
    rbipc_shm_header_t *hdr, rbipc_slot_t *slot, uint64_t t_ticket,
    uint64_t timeout_ns, uint64_t *RBIPC_RESTRICT t) {
    if (RBIPC_UNLIKELY(timeout_ns == 0)) {
        return RBIPC_ERR_FULL;
    }
    if (RBIPC_UNLIKELY(rbipc_ring_is_shutdown(hdr))) {
        return RBIPC_ERR_SHUTDOWN;
    }
    uint32_t idx = rbipc_ring_slot_idx(ring, t_ticket);
    if (!ring->is_trusted) {
        rbipc_audit_recover_dead_consumer_ex(
            hdr, slot, t_ticket, ring->is_soa ? &ring->soa_seqs[idx] : nullptr);
    }
    RBIPC_ATOMIC(uint64_t) *seq_ptr = rbipc_ring_seq_ptr(ring, idx);
    uint64_t initial_seq = atomic_load_explicit(seq_ptr, memory_order_acquire);
    if (RBIPC_LIKELY(
            rbipc_slot_is_vacant_any(initial_seq, t_ticket, ring->is_packed))) {
        *t = atomic_load_explicit(&hdr->write_ticket, memory_order_relaxed);
        return RBIPC_OK;
    }

    rbipc_io_slot_pred_ctx_t ctx = {
        .hdr = hdr,
        .seq_ptr = seq_ptr,
        .ticket = t_ticket,
        .is_packed = ring->is_packed,
    };

    /* Phase 1: Micro-spin if adaptive wait policy is configured */
    if (ring && (rbipc_ring_wait_policy(ring) & RBIPC_WAIT_ADAPTIVE)) {
        if (rbipc_io_spin_wait_vacant(hdr, seq_ptr, t_ticket,
                                      ring->is_packed)) {
            *t = atomic_load_explicit(&hdr->write_ticket, memory_order_relaxed);
            return RBIPC_OK;
        }
    }

    /* Tier 1: Hardware-assisted monitor-wait (WAITPKG / WFET) */
    if (rbipc_io_hardware_wait(ring, seq_ptr, rbipc_io_pred_slot_vacant,
                               &ctx)) {
        *t = atomic_load_explicit(&hdr->write_ticket, memory_order_relaxed);
        return RBIPC_OK;
    }

    /* Phase 2: Passive Futex Sleep with Dekker-style double-check */
    rbipc_sync_register_waiter(&hdr->write_waiters);

    uint64_t seq = atomic_load_explicit(seq_ptr, memory_order_acquire);
    if (RBIPC_LIKELY(
            rbipc_slot_is_vacant_any(seq, t_ticket, ring->is_packed))) {
        rbipc_sync_deregister_waiter(&hdr->write_waiters);
        *t = atomic_load_explicit(&hdr->write_ticket, memory_order_relaxed);
        return RBIPC_OK;
    }
    if (RBIPC_UNLIKELY(rbipc_ring_is_shutdown(hdr))) {
        rbipc_sync_deregister_waiter(&hdr->write_waiters);
        return RBIPC_ERR_SHUTDOWN;
    }

    /* Wait-free (wCQ) slow path: render cooperative assistance to any stalled
     * peers before suspending on the futex. */
    if (RBIPC_UNLIKELY(ring->is_wait_free)) {
        rbipc_waitfree_cooperative_help(ring);
    }

    int rc = rbipc_sync_wait_slot_registered(
        sync_state, seq_ptr, seq, &hdr->write_futex_seq, &hdr->write_waiters,
        &hdr->shutdown_flag);
    if (RBIPC_UNLIKELY(rc != 0)) {
        return rc;
    }
    *t = atomic_load_explicit(&hdr->write_ticket, memory_order_relaxed);
    return RBIPC_OK;
}

/**
 * @brief Handle backoff progression and futex suspension when reader encounters
 * empty ring.
 */
static int rbipc_io_handle_read_backoff_ex(
    rbipc_ring_t *ring, rbipc_sync_state_t *RBIPC_RESTRICT sync_state,
    rbipc_shm_header_t *hdr, rbipc_slot_t *slot, uint64_t t,
    uint64_t timeout_ns, uint64_t *RBIPC_RESTRICT out_next_t,
    bool *RBIPC_RESTRICT out_short_chase) {
    if (out_short_chase) {
        *out_short_chase = false;
    }
    if (RBIPC_UNLIKELY(timeout_ns == 0)) {
        return RBIPC_ERR_EMPTY;
    }

    if (RBIPC_UNLIKELY(ring->is_wait_free)) {
        rbipc_waitfree_cooperative_help(ring);
    }

    uint32_t idx = rbipc_ring_slot_idx(ring, t);
    if (!ring->is_trusted) {
        rbipc_audit_recover_dead_producer_ex(
            hdr, slot, t, ring->is_soa ? &ring->soa_seqs[idx] : nullptr);
    }

    if (RBIPC_UNLIKELY(rbipc_ring_is_drained_on_shutdown(hdr, t))) {
        return RBIPC_ERR_SHUTDOWN;
    }

    RBIPC_ATOMIC(uint64_t) *seq_ptr = rbipc_ring_seq_ptr(ring, idx);
    rbipc_io_slot_pred_ctx_t ctx = {
        .hdr = hdr,
        .seq_ptr = seq_ptr,
        .ticket = t,
        .is_packed = ring->is_packed,
    };

    /* Phase 1: Micro-spin if adaptive wait policy is configured */
    if (ring && (rbipc_ring_wait_policy(ring) & RBIPC_WAIT_ADAPTIVE)) {
        uint32_t spins =
            rbipc_io_spin_wait_ready(hdr, seq_ptr, t, ring->is_packed);
        if (spins > 0U) {
            if (out_short_chase && spins <= 8U) {
                *out_short_chase = true;
            }
            *out_next_t =
                atomic_load_explicit(&hdr->read_ticket, memory_order_relaxed);
            return RBIPC_OK;
        }
    }

    /* Tier 1: Hardware-assisted monitor-wait (WAITPKG / WFET) */
    if (rbipc_io_hardware_wait(ring, seq_ptr, rbipc_io_pred_slot_ready, &ctx)) {
        *out_next_t =
            atomic_load_explicit(&hdr->read_ticket, memory_order_relaxed);
        return RBIPC_OK;
    }

    /* Phase 2: Passive Futex Sleep with Dekker-style double-check */
    rbipc_sync_register_waiter(&hdr->futex_waiters);

    uint64_t seq = atomic_load_explicit(seq_ptr, memory_order_acquire);
    if (RBIPC_LIKELY(rbipc_slot_is_ready_any(seq, t, ring->is_packed))) {
        rbipc_sync_deregister_waiter(&hdr->futex_waiters);
        *out_next_t =
            atomic_load_explicit(&hdr->read_ticket, memory_order_relaxed);
        return RBIPC_OK;
    }
    if (RBIPC_UNLIKELY(rbipc_ring_is_drained_on_shutdown(hdr, t))) {
        rbipc_sync_deregister_waiter(&hdr->futex_waiters);
        return RBIPC_ERR_SHUTDOWN;
    }

    int rc = rbipc_sync_wait_slot_registered(
        sync_state, seq_ptr, seq, &hdr->futex_seq, &hdr->futex_waiters,
        &hdr->shutdown_flag);
    if (RBIPC_UNLIKELY(rc != 0)) {
        return rc;
    }

    /* Unified ticket-hole audit & healing */
    if (!ring->is_trusted) {
        rbipc_audit_check_and_heal_ticket_hole_ex(
            hdr, slot, ring->is_soa ? &ring->soa_seqs[idx] : nullptr, t,
            sync_state);
    }

    *out_next_t = atomic_load_explicit(&hdr->read_ticket, memory_order_relaxed);
    return RBIPC_OK;
}

static int rbipc_io_handle_read_backoff(
    rbipc_ring_t *ring, rbipc_sync_state_t *RBIPC_RESTRICT sync_state,
    rbipc_shm_header_t *hdr, rbipc_slot_t *slot, uint64_t t,
    uint64_t timeout_ns, uint64_t *RBIPC_RESTRICT out_next_t) {
    return rbipc_io_handle_read_backoff_ex(ring, sync_state, hdr, slot, t,
                                           timeout_ns, out_next_t, nullptr);
}

/* ============================================================================
 * Public Single-Item Write Interface
 * ============================================================================
 */

RBIPC_LEAF
int rbipc_reserve_write_timeout(rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t len,
                                uint64_t timeout_ns,
                                void **RBIPC_RESTRICT out_buf,
                                uint64_t *RBIPC_RESTRICT ticket) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr || !out_buf || !ticket ||
                       len > ring->cached_slot_size ||
                       (ring->is_packed && len > RBIPC_PACKED_MAX_LEN))) {
        return RBIPC_ERR_INVAL;
    }

    rbipc_shm_header_t *hdr = ring->hdr;
    const uint32_t cap = ring->cached_capacity;
    rbipc_slot_t *slots = RBIPC_SLOTS(ring);

    rbipc_sync_state_t sync_state;
    rbipc_sync_state_init(&sync_state, timeout_ns);

    /* Bounded FAA Fast Path for Unbounded Blocking Writes (Nikolaev SCQ
     * Pattern)
     */
    if (RBIPC_LIKELY(timeout_ns == UINT64_MAX)) {
        for (;;) {
            if (RBIPC_UNLIKELY(rbipc_ring_is_shutdown(hdr))) {
                return RBIPC_ERR_SHUTDOWN;
            }

            uint64_t wt =
                atomic_load_explicit(&hdr->write_ticket, memory_order_relaxed);
            rbipc_tls_shadow_t *shadow = rbipc_io_tls_shadow(ring);
            uint64_t rt = shadow->cached_read_ticket;

            if (RBIPC_LIKELY(wt < rt + (uint64_t)cap)) {
                uint64_t t = atomic_fetch_add_explicit(&hdr->write_ticket, 1,
                                                       memory_order_acq_rel);
                uint32_t idx = rbipc_ring_slot_idx(ring, t);
                rbipc_slot_t *slot = &slots[idx];
                RBIPC_ATOMIC(uint64_t) *seq_ptr = rbipc_ring_seq_ptr(ring, idx);
                uint64_t seq =
                    atomic_load_explicit(seq_ptr, memory_order_acquire);

                if (RBIPC_LIKELY(
                        rbipc_slot_is_vacant_any(seq, t, ring->is_packed))) {
                    if (RBIPC_UNLIKELY(rbipc_io_complete_write_reservation(
                                           ring, slot, t, out_buf, ticket) !=
                                       RBIPC_OK)) {
                        /* Turn stolen by the ticket-hole healer while this
                         * producer was preempted; the slot is POISONED and
                         * skipped by consumers. Retry with a fresh ticket. */
                        continue;
                    }
                    return RBIPC_OK;
                }

                /* Slot is behind: wait specifically on slot t until consumer
                 * frees it
                 */
                uint64_t dummy_t = t;
                while (!rbipc_slot_is_vacant_any(seq, t, ring->is_packed)) {
                    if (RBIPC_UNLIKELY(rbipc_ring_is_shutdown(hdr))) {
                        seq =
                            atomic_load_explicit(seq_ptr, memory_order_acquire);
                        if (rbipc_slot_is_vacant_any(seq, t, ring->is_packed)) {
                            (void)rbipc_abort_write(ring, t);
                        }
                        return RBIPC_ERR_SHUTDOWN;
                    }
                    if (RBIPC_UNLIKELY(
                            !ring->is_trusted &&
                            rbipc_slot_turn_stolen(seq, t, ring->is_packed))) {
                        /* Turn stolen while this producer was preempted
                         * (ticket-hole healer poison + consumer skip-release):
                         * the word never returns to this generation, so
                         * waiting for vacancy would spin forever. Abandon the
                         * ticket and retry with a fresh claim. */
                        break;
                    }
                    int rc = rbipc_io_handle_write_backoff(
                        ring, &sync_state, hdr, slot, t, timeout_ns, &dummy_t);
                    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
                        if (rc == RBIPC_ERR_SHUTDOWN) {
                            seq = atomic_load_explicit(seq_ptr,
                                                       memory_order_acquire);
                            if (rbipc_slot_is_vacant_any(seq, t,
                                                         ring->is_packed)) {
                                (void)rbipc_abort_write(ring, t);
                            }
                        }
                        return rc;
                    }
                    seq = atomic_load_explicit(seq_ptr, memory_order_acquire);
                }
                if (RBIPC_UNLIKELY(
                        !rbipc_slot_is_vacant_any(seq, t, ring->is_packed))) {
                    /* Stolen turn (loop exited via the theft break, not
                     * vacancy): retry with a fresh ticket. */
                    continue;
                }
                if (RBIPC_UNLIKELY(rbipc_io_complete_write_reservation(
                                       ring, slot, t, out_buf, ticket) !=
                                   RBIPC_OK)) {
                    continue;
                }
                return RBIPC_OK;
            }

            /* Shadow cache exhausted (wt >= rt + cap): inspect slot[wt]
             * directly instead of immediately loading hdr->read_ticket, keeping
             * hdr->read_ticket exclusive on the consumer core under full-ring
             * saturation. Only refresh cached_read_ticket when slot[wt + 1] is
             * also vacant (consumer has drained >= 2 slots ahead). */
            uint32_t idx = rbipc_ring_slot_idx(ring, wt);
            rbipc_slot_t *full_slot = &slots[idx];
            uint64_t seq = atomic_load_explicit(rbipc_ring_seq_ptr(ring, idx),
                                                memory_order_acquire);
            if (RBIPC_LIKELY(
                    rbipc_slot_is_vacant_any(seq, wt, ring->is_packed))) {
                if (cap >= 2U) {
                    uint32_t next_idx = rbipc_ring_slot_idx(ring, wt + 1);
                    uint64_t next_seq =
                        atomic_load_explicit(rbipc_ring_seq_ptr(ring, next_idx),
                                             memory_order_relaxed);
                    if (rbipc_slot_is_vacant_any(next_seq, wt + 1,
                                                 ring->is_packed)) {
                        shadow->cached_read_ticket = atomic_load_explicit(
                            &hdr->read_ticket, memory_order_relaxed);
                    }
                }
                if (RBIPC_LIKELY(
                        rbipc_io_try_claim_write_ticket(hdr, &wt, 1))) {
                    if (RBIPC_UNLIKELY(rbipc_io_complete_write_reservation(
                                           ring, full_slot, wt, out_buf,
                                           ticket) != RBIPC_OK)) {
                        continue;
                    }
                    return RBIPC_OK;
                }
                rbipc_cpu_pause();
            } else if (rbipc_seq_is_behind_any(seq, wt, ring->is_packed)) {
                uint64_t dummy_wt = wt;
                int rc = rbipc_io_handle_write_backoff(ring, &sync_state, hdr,
                                                       full_slot, wt,
                                                       timeout_ns, &dummy_wt);
                if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
                    return rc;
                }
                if (cap >= 4U &&
                    (rbipc_ring_wait_policy(ring) & RBIPC_WAIT_ADAPTIVE)) {
                    rbipc_sync_spin_pause(rbipc_sync_spin_count());
                    shadow->cached_read_ticket = atomic_load_explicit(
                        &hdr->read_ticket, memory_order_relaxed);
                }
            } else {
                rbipc_cpu_pause();
            }
        }
    }

    /* Standard Bounded CAS Path for Finite-Timeout and Nonblocking Writes */
    uint64_t t = atomic_load_explicit(&hdr->write_ticket, memory_order_relaxed);
    for (;;) {
        if (RBIPC_UNLIKELY(rbipc_ring_is_shutdown(hdr))) {
            return RBIPC_ERR_SHUTDOWN;
        }

        uint32_t idx = rbipc_ring_slot_idx(ring, t);
        rbipc_slot_t *slot = &slots[idx];
        uint64_t seq = atomic_load_explicit(rbipc_ring_seq_ptr(ring, idx),
                                            memory_order_acquire);

        if (RBIPC_LIKELY(rbipc_slot_is_vacant_any(seq, t, ring->is_packed))) {
            if (RBIPC_LIKELY(rbipc_io_try_claim_write_ticket(hdr, &t, 1))) {
                if (RBIPC_UNLIKELY(rbipc_io_complete_write_reservation(
                                       ring, slot, t, out_buf, ticket) !=
                                   RBIPC_OK)) {
                    if (RBIPC_UNLIKELY(rbipc_sync_is_expired(
                            &sync_state, rbipc_clock_monotonic_ns()))) {
                        return (timeout_ns == 0) ? RBIPC_ERR_FULL
                                                 : RBIPC_ERR_TIMEOUT;
                    }
                    continue;
                }
                return RBIPC_OK;
            }
            rbipc_cpu_pause();
        } else if (rbipc_seq_is_behind_any(seq, t, ring->is_packed)) {
            int rc = rbipc_io_handle_write_backoff(ring, &sync_state, hdr, slot,
                                                   t, timeout_ns, &t);
            if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
                return rc;
            }
        } else {
            if (RBIPC_UNLIKELY(rbipc_sync_is_expired(
                    &sync_state, rbipc_clock_monotonic_ns()))) {
                return (timeout_ns == 0) ? RBIPC_ERR_FULL : RBIPC_ERR_TIMEOUT;
            }
            t = atomic_load_explicit(&hdr->write_ticket, memory_order_relaxed);
            rbipc_cpu_pause();
        }
    }
}

RBIPC_LEAF
int rbipc_reserve_write(rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t len,
                        void **RBIPC_RESTRICT out_buf,
                        uint64_t *RBIPC_RESTRICT ticket) {
    return rbipc_reserve_write_timeout(ring, len, UINT64_MAX, out_buf, ticket);
}

RBIPC_LEAF
int rbipc_reserve_write_nonblock(rbipc_ring_t *RBIPC_RESTRICT ring,
                                 uint32_t len, void **RBIPC_RESTRICT out_buf,
                                 uint64_t *RBIPC_RESTRICT ticket) {
    return rbipc_reserve_write_timeout(ring, len, 0, out_buf, ticket);
}

static int rbipc_commit_write_core(rbipc_ring_t *RBIPC_RESTRICT ring,
                                   uint64_t ticket, uint32_t written_len,
                                   bool do_mpk_deny, bool do_help) {
    if (RBIPC_UNLIKELY(
            !ring || !ring->hdr || written_len > ring->cached_slot_size ||
            (ring->is_packed && written_len > RBIPC_PACKED_MAX_LEN))) {
        return RBIPC_ERR_INVAL;
    }

    rbipc_shm_header_t *hdr = ring->hdr;
    uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
    rbipc_slot_t *slot = (rbipc_slot_t *)RBIPC_ASSUME_ALIGNED(&ring->slots[idx],
                                                              RBIPC_CACHE_LINE);

    RBIPC_ATOMIC(uint64_t) *seq_ptr = rbipc_ring_seq_ptr(ring, idx);
    if (ring->is_trusted) {
        if (ring->is_packed) {
            uint64_t packed =
                rbipc_slot_pack(ticket + 1, written_len, RBIPC_SLOT_COMMITTED);
            atomic_store_explicit(seq_ptr, packed, memory_order_release);
        } else {
            atomic_store_explicit(rbipc_ring_len_ptr(ring, idx), written_len,
                                  memory_order_relaxed);
            atomic_store_explicit(seq_ptr, ticket + 1, memory_order_release);
        }
    } else if (ring->is_packed) {
        if (RBIPC_UNLIKELY(
                !rbipc_slot_commit_packed(slot, ticket, written_len))) {
            /* The packed poisoner won the sequence-word CAS between
             * reservation and commit; the turn is skipped by consumers. Never
             * publish over a poison. */
            return RBIPC_ERR_BUSY;
        }
        if (RBIPC_UNLIKELY(ring->is_soa)) {
            uint64_t pub =
                rbipc_slot_pack(ticket + 1, written_len, RBIPC_SLOT_COMMITTED);
            atomic_store_explicit(&ring->soa_seqs[idx], pub,
                                  memory_order_release);
        }
    } else {
        if (RBIPC_UNLIKELY(!rbipc_slot_commit(slot, ticket, written_len))) {
            /* Slot was poisoned between reservation and commit (audit
             * recovery); the turn is skipped by consumers. Never publish over
             * a poison. */
            return RBIPC_ERR_BUSY;
        }
        if (RBIPC_UNLIKELY(ring->is_soa)) {
            atomic_store_explicit(&ring->soa_seqs[idx], ticket + 1,
                                  memory_order_release);
        }
    }

    if (RBIPC_UNLIKELY(ring->is_cxl)) {
        if (ring->is_soa && ring->is_trusted && !ring->is_packed) {
            rbipc_clwb(&ring->soa_lens[idx]);
        }
        rbipc_clwb(seq_ptr);
        if (ring->is_soa && !ring->is_trusted) {
            rbipc_clwb(&ring->soa_seqs[idx]);
        }
        rbipc_clwb_fence();
    }
    if (do_mpk_deny && RBIPC_UNLIKELY(ring->is_isolated)) {
        rbipc_mpk_deny_write(ring);
    }
    if (do_help && RBIPC_UNLIKELY(ring->is_wait_free)) {
        rbipc_waitfree_cooperative_help(ring);
    }

    rbipc_sync_fast_wake_fence();
    if (RBIPC_UNLIKELY(rbipc_sync_has_waiters(&hdr->futex_waiters))) {
        if (rbipc_futex_wake_slot(seq_ptr, 1) <= 0) {
            rbipc_sync_wake_one(&hdr->futex_seq, &hdr->futex_waiters);
        }
    }
    rbipc_reactor_signal(ring);

    return RBIPC_OK;
}

RBIPC_LEAF
int rbipc_commit_write_nohelp(rbipc_ring_t *RBIPC_RESTRICT ring,
                              uint64_t ticket, uint32_t written_len) {
    return rbipc_commit_write_core(ring, ticket, written_len, false, false);
}

RBIPC_LEAF
int rbipc_commit_write(rbipc_ring_t *RBIPC_RESTRICT ring, uint64_t ticket,
                       uint32_t written_len) {
    return rbipc_commit_write_core(ring, ticket, written_len, true, true);
}

RBIPC_LEAF
int rbipc_abort_write(rbipc_ring_t *RBIPC_RESTRICT ring, uint64_t ticket) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr)) {
        return RBIPC_ERR_INVAL;
    }

    rbipc_shm_header_t *hdr = ring->hdr;
    uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
    rbipc_slot_t *slot = (rbipc_slot_t *)RBIPC_ASSUME_ALIGNED(&ring->slots[idx],
                                                              RBIPC_CACHE_LINE);

    bool aborted = false;
    if (RBIPC_UNLIKELY(ring->is_trusted && !ring->is_packed)) {
        /* Trusted unpacked mode (AoS or SoA) does not inspect slot->state on
         * the reader hot path; encode poison via sentinel length UINT32_MAX
         * (> cached_slot_size), which rbipc_io_complete_read_acquisition() and
         * rbipc_batch_populate_acquired() detect with zero extra branches. */
        /* M-d: the sentinel length is stored BEFORE the ownership CAS, so a
         * helper concurrently completing this exact write turn (wait-free
         * help engine) would end up with its committed payload length
         * corrupted by our blind store. Neutralize any pending/claimed WRITE
         * help request for this ticket first; if one is still in flight after
         * the bounded wait, refuse to touch the slot. */
        if (RBIPC_UNLIKELY(ring->is_wait_free)) {
            int help_rc = rbipc_waitfree_cancel_write_help(ring, ticket);
            if (RBIPC_UNLIKELY(help_rc != RBIPC_OK)) {
                return RBIPC_ERR_BUSY;
            }
        }
        RBIPC_ATOMIC(uint64_t) *seq_ptr = rbipc_ring_seq_ptr(ring, idx);
        uint64_t expected = ticket;
        if (atomic_load_explicit(seq_ptr, memory_order_acquire) == expected) {
            atomic_store_explicit(rbipc_ring_len_ptr(ring, idx), UINT32_MAX,
                                  memory_order_relaxed);
            atomic_store_explicit(&slot->state, RBIPC_SLOT_POISONED,
                                  memory_order_relaxed);
            aborted = atomic_compare_exchange_strong_explicit(
                seq_ptr, &expected, ticket + 1, memory_order_release,
                memory_order_relaxed);
        }
    } else if (RBIPC_UNLIKELY(ring->is_soa && ring->is_trusted)) {
        RBIPC_ATOMIC(uint64_t) *seq_ptr = &ring->soa_seqs[idx];
        uint64_t expected = rbipc_slot_pack(ticket, 0, RBIPC_SLOT_EMPTY);
        uint64_t poisoned = rbipc_slot_pack(ticket + 1, 0, RBIPC_SLOT_POISONED);
        aborted = atomic_compare_exchange_strong_explicit(
            seq_ptr, &expected, poisoned, memory_order_release,
            memory_order_relaxed);
    } else if (RBIPC_UNLIKELY(ring->is_packed)) {
        aborted = rbipc_slot_poison_packed(slot, ticket);
        if (aborted && RBIPC_UNLIKELY(ring->is_soa)) {
            atomic_store_explicit(
                &ring->soa_seqs[idx],
                rbipc_slot_pack(ticket + 1, 0, RBIPC_SLOT_POISONED),
                memory_order_release);
        }
    } else {
        aborted = rbipc_slot_poison(slot, ticket);
        if (aborted && RBIPC_UNLIKELY(ring->is_soa)) {
            atomic_store_explicit(&ring->soa_seqs[idx], ticket + 1,
                                  memory_order_release);
        }
    }

    if (ring->is_cxl && aborted) {
        rbipc_clwb(rbipc_ring_seq_ptr(ring, idx));
        if (ring->is_soa && !ring->is_trusted) {
            rbipc_clwb(&ring->soa_seqs[idx]);
        }
        rbipc_clwb_fence();
    }
    if (ring->is_isolated) {
        rbipc_mpk_deny_write(ring);
    }
    if (ring->is_wait_free) {
        rbipc_waitfree_cooperative_help(ring);
    }

    if (aborted) {
        atomic_fetch_add_explicit(&hdr->poisoned_slots_count, 1,
                                  memory_order_relaxed);
        rbipc_sync_fast_wake_fence();
        if (RBIPC_UNLIKELY(rbipc_sync_has_waiters(&hdr->futex_waiters))) {
            rbipc_sync_wake_all(&hdr->futex_seq, &hdr->futex_waiters);
        }
        rbipc_reactor_signal(ring);
        return RBIPC_OK;
    }

    return RBIPC_ERR_BUSY;
}

/* ============================================================================
 * Public Single-Item Read Interface
 * ============================================================================
 */

static int rbipc_read_acquire_timeout_core(rbipc_ring_t *RBIPC_RESTRICT ring,
                                           uint64_t timeout_ns,
                                           const void **RBIPC_RESTRICT out_buf,
                                           uint32_t *RBIPC_RESTRICT out_len,
                                           uint64_t *RBIPC_RESTRICT ticket) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr || !out_buf || !out_len ||
                       !ticket)) {
        return RBIPC_ERR_INVAL;
    }

    rbipc_shm_header_t *hdr = ring->hdr;
    rbipc_slot_t *slots = RBIPC_SLOTS(ring);
    rbipc_sync_state_t sync_state;
    rbipc_sync_state_init(&sync_state, timeout_ns);

    /* Bounded FAA Fast Path for Unbounded Blocking Reads (Nikolaev SCQ Pattern)
     */
    if (RBIPC_LIKELY(timeout_ns == UINT64_MAX)) {
        for (;;) {
            uint64_t rt =
                atomic_load_explicit(&hdr->read_ticket, memory_order_relaxed);
            if (RBIPC_UNLIKELY(rbipc_ring_is_drained_on_shutdown(hdr, rt))) {
                return RBIPC_ERR_SHUTDOWN;
            }

            rbipc_tls_shadow_t *shadow = rbipc_io_tls_shadow(ring);
            uint64_t wt = shadow->cached_write_ticket;

            if (RBIPC_LIKELY(rt < wt)) {
                uint64_t t = atomic_fetch_add_explicit(&hdr->read_ticket, 1,
                                                       memory_order_acq_rel);
                uint32_t idx = rbipc_ring_slot_idx(ring, t);
                rbipc_slot_t *slot = &slots[idx];
                RBIPC_ATOMIC(uint64_t) *seq_ptr = rbipc_ring_seq_ptr(ring, idx);
                uint64_t seq =
                    atomic_load_explicit(seq_ptr, memory_order_acquire);

                if (RBIPC_LIKELY(
                        rbipc_slot_is_ready_any(seq, t, ring->is_packed))) {
                    return rbipc_io_complete_read_acquisition(
                        ring, slot, t, seq, out_buf, out_len, ticket);
                }

                /* Slot is behind: wait specifically on slot t until producer
                 * commits it
                 */
                uint64_t dummy_t = t;
                while (!rbipc_slot_is_ready_any(seq, t, ring->is_packed)) {
                    if (RBIPC_UNLIKELY(
                            rbipc_ring_is_drained_on_shutdown(hdr, t))) {
                        return RBIPC_ERR_SHUTDOWN;
                    }
                    int rc = rbipc_io_handle_read_backoff(
                        ring, &sync_state, hdr, slot, t, timeout_ns, &dummy_t);
                    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
                        return rc;
                    }
                    seq = atomic_load_explicit(seq_ptr, memory_order_acquire);
                }
                return rbipc_io_complete_read_acquisition(
                    ring, slot, t, seq, out_buf, out_len, ticket);
            }

            /* Shadow cache exhausted (rt >= wt): inspect slot[rt] directly
             * instead of immediately loading hdr->write_ticket, keeping
             * hdr->write_ticket exclusive on the producer core under empty-ring
             * saturation. Only refresh cached_write_ticket when slot[rt + 1] is
             * also ready (producer is >= 2 slots ahead). */
            uint32_t idx = rbipc_ring_slot_idx(ring, rt);
            rbipc_slot_t *empty_slot = &slots[idx];
            uint64_t seq = atomic_load_explicit(rbipc_ring_seq_ptr(ring, idx),
                                                memory_order_acquire);
            if (RBIPC_LIKELY(
                    rbipc_slot_is_ready_any(seq, rt, ring->is_packed))) {
                if (ring->cached_capacity >= 2U) {
                    uint32_t next_idx = rbipc_ring_slot_idx(ring, rt + 1);
                    uint64_t next_seq =
                        atomic_load_explicit(rbipc_ring_seq_ptr(ring, next_idx),
                                             memory_order_relaxed);
                    if (rbipc_slot_is_ready_any(next_seq, rt + 1,
                                                ring->is_packed)) {
                        shadow->cached_write_ticket = atomic_load_explicit(
                            &hdr->write_ticket, memory_order_relaxed);
                    }
                }
                if (RBIPC_LIKELY(rbipc_io_try_claim_read_ticket(hdr, &rt, 1))) {
                    return rbipc_io_complete_read_acquisition(
                        ring, empty_slot, rt, seq, out_buf, out_len, ticket);
                }
                rbipc_cpu_pause();
            } else if (rbipc_seq_is_behind_any(seq, rt + 1, ring->is_packed)) {
                uint64_t dummy_rt = rt;
                bool short_chase = false;
                int rc = rbipc_io_handle_read_backoff_ex(
                    ring, &sync_state, hdr, empty_slot, rt, timeout_ns,
                    &dummy_rt, &short_chase);
                if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
                    return rc;
                }
                /* Streaming empty-ring hysteresis: only when the consumer
                 * repeatedly catches the producer mid-commit (2+ consecutive
                 * ultra-short spin wakeups <= 8 PAUSEs) yield a brief, bounded
                 * pure-CPU window (~1 us) so the producer builds a mini-batch
                 * uncontended. Ping-pong and idle wakeups never trigger this
                 * path (0 ns latency overhead). */
                if (short_chase && ring->cached_capacity >= 4U &&
                    (rbipc_ring_wait_policy(ring) & RBIPC_WAIT_ADAPTIVE)) {
                    if (++shadow->read_chase_streak >= 2U) {
                        shadow->read_chase_streak = 0U;
                        rbipc_sync_spin_pause(rbipc_sync_spin_count());
                        shadow->cached_write_ticket = atomic_load_explicit(
                            &hdr->write_ticket, memory_order_relaxed);
                    }
                } else {
                    shadow->read_chase_streak = 0U;
                }
            } else {
                rbipc_cpu_pause();
            }
        }
    }

    /* Standard Bounded CAS Path for Finite-Timeout and Nonblocking Reads */
    uint64_t t = atomic_load_explicit(&hdr->read_ticket, memory_order_relaxed);
    for (;;) {
        if (RBIPC_UNLIKELY(rbipc_ring_is_drained_on_shutdown(hdr, t))) {
            return RBIPC_ERR_SHUTDOWN;
        }

        uint32_t idx = rbipc_ring_slot_idx(ring, t);
        rbipc_slot_t *slot = &slots[idx];
        uint64_t seq = atomic_load_explicit(rbipc_ring_seq_ptr(ring, idx),
                                            memory_order_acquire);

        if (RBIPC_LIKELY(rbipc_slot_is_ready_any(seq, t, ring->is_packed))) {
            if (RBIPC_LIKELY(rbipc_io_try_claim_read_ticket(hdr, &t, 1))) {
                return rbipc_io_complete_read_acquisition(
                    ring, slot, t, seq, out_buf, out_len, ticket);
            }
            rbipc_cpu_pause();
        } else if (rbipc_seq_is_behind_any(seq, t + 1, ring->is_packed)) {
            int rc = rbipc_io_handle_read_backoff(ring, &sync_state, hdr, slot,
                                                  t, timeout_ns, &t);
            if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
                return rc;
            }
        } else {
            if (RBIPC_UNLIKELY(rbipc_sync_is_expired(
                    &sync_state, rbipc_clock_monotonic_ns()))) {
                return (timeout_ns == 0) ? RBIPC_ERR_EMPTY : RBIPC_ERR_TIMEOUT;
            }
            t = atomic_load_explicit(&hdr->read_ticket, memory_order_relaxed);
            rbipc_cpu_pause();
        }
    }
}

/**
 * @brief Acquire the next committed message with self-releasing poison claims
 * (Zero-Copy).
 *
 * @details Every @ref RBIPC_ERR_POISONED exit of the core carries a claimed
 * read ticket, but the poisoner has already advanced the turn's sequence past
 * it, so the ticket can never yield a message. The claim is released here so
 * the slot recycles for the next capacity wrap even when the caller simply
 * retries; @p ticket reports the skipped turn for telemetry.
 */
int rbipc_read_acquire_timeout(rbipc_ring_t *RBIPC_RESTRICT ring,
                               uint64_t timeout_ns,
                               const void **RBIPC_RESTRICT out_buf,
                               uint32_t *RBIPC_RESTRICT out_len,
                               uint64_t *RBIPC_RESTRICT ticket) {
    int rc = rbipc_read_acquire_timeout_core(ring, timeout_ns, out_buf, out_len,
                                             ticket);
    if (RBIPC_UNLIKELY(rc == RBIPC_ERR_POISONED)) {
        /* Phase 20.7 (untrusted 8P/8C sustained-load wedge): the contract
         * previously required the caller to release a POISONED claim, and a
         * single missed release left the slot POISONED forever — every
         * producer crossing the slot on a later wrap failed its ownership
         * mark (POISONED fails closed), abandoned the turn, and the consumer
         * holding the slot's next turn then waited for a sequence that could
         * never advance. Mirrors the self-release rbipc_read_timeout has
         * always performed. A caller release after this point fails closed
         * with RBIPC_ERR_TIMEOUT (double-release arbitration). */
        (void)rbipc_read_release(ring, *ticket);
    }
    return rc;
}

RBIPC_LEAF
int rbipc_read_acquire(rbipc_ring_t *RBIPC_RESTRICT ring,
                       const void **RBIPC_RESTRICT out_buf,
                       uint32_t *RBIPC_RESTRICT out_len,
                       uint64_t *RBIPC_RESTRICT ticket) {
    return rbipc_read_acquire_timeout(ring, UINT64_MAX, out_buf, out_len,
                                      ticket);
}

RBIPC_LEAF
int rbipc_read_acquire_nonblock(rbipc_ring_t *RBIPC_RESTRICT ring,
                                const void **RBIPC_RESTRICT out_buf,
                                uint32_t *RBIPC_RESTRICT out_len,
                                uint64_t *RBIPC_RESTRICT ticket) {
    return rbipc_read_acquire_timeout(ring, 0, out_buf, out_len, ticket);
}

RBIPC_LEAF
int rbipc_read_release(rbipc_ring_t *RBIPC_RESTRICT ring, uint64_t ticket) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr)) {
        return RBIPC_ERR_INVAL;
    }

    rbipc_shm_header_t *hdr = ring->hdr;
    const uint32_t cap = ring->cached_capacity;
    uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
    rbipc_slot_t *slot = (rbipc_slot_t *)RBIPC_ASSUME_ALIGNED(&ring->slots[idx],
                                                              RBIPC_CACHE_LINE);
    RBIPC_ATOMIC(uint64_t) *seq_ptr = rbipc_ring_seq_ptr(ring, idx);

    bool released = true;
    if (ring->is_trusted) {
        /* Trusted rings still maintain consumer lease bookkeeping
         * (mark_acquired at acquire), so release must clear it — otherwise
         * every long-released slot keeps a stale live lease and
         * rbipc_revoke_expired_leases() scans zombie entries. Producer_pid is
         * never set on trusted rings (no reservation mark). */
        atomic_store_explicit(&slot->consumer_pid, 0, memory_order_relaxed);
        atomic_store_explicit(&slot->acquire_timestamp_ns, 0,
                              memory_order_relaxed);
        if (ring->is_packed) {
            uint64_t next_packed =
                rbipc_slot_pack(ticket + cap, 0, RBIPC_SLOT_EMPTY);
            atomic_store_explicit(seq_ptr, next_packed, memory_order_release);
        } else {
            atomic_store_explicit(seq_ptr, ticket + cap, memory_order_release);
        }
    } else if (ring->is_packed) {
        pid_t expected_pid = (atomic_load_explicit(&hdr->lease_timeout_ns,
                                                   memory_order_relaxed) > 0)
                                 ? ring->cached_pid
                                 : 0;
        if (expected_pid > 0) {
            uint32_t exp = (uint32_t)expected_pid;
            if (!atomic_compare_exchange_strong_explicit(
                    &slot->consumer_pid, &exp, 0, memory_order_acq_rel,
                    memory_order_relaxed)) {
                released = false;
            } else {
                atomic_store_explicit(&slot->acquire_timestamp_ns, 0,
                                      memory_order_relaxed);
                released = rbipc_slot_release_packed(slot, ticket, cap);
            }
        } else {
            atomic_store_explicit(&slot->consumer_pid, 0, memory_order_relaxed);
            atomic_store_explicit(&slot->acquire_timestamp_ns, 0,
                                  memory_order_relaxed);
            released = rbipc_slot_release_packed(slot, ticket, cap);
        }
        if (RBIPC_UNLIKELY(!released)) {
            return RBIPC_ERR_TIMEOUT;
        }
        if (RBIPC_UNLIKELY(ring->is_soa)) {
            uint64_t rel = rbipc_slot_pack(ticket + cap, 0, RBIPC_SLOT_EMPTY);
            atomic_store_explicit(&ring->soa_seqs[idx], rel,
                                  memory_order_release);
        }
    } else {
        pid_t expected_pid = (atomic_load_explicit(&hdr->lease_timeout_ns,
                                                   memory_order_relaxed) > 0)
                                 ? ring->cached_pid
                                 : 0;
        released = rbipc_slot_release_ex(slot, ticket, cap, expected_pid);
        if (RBIPC_UNLIKELY(!released)) {
            /* Lost the release arbitration (already released by a peer, or
             * lease-revoked by the audit engine). The raw release contract
             * reports RBIPC_ERR_TIMEOUT; the wait-free release wrapper
             * maps an already-resolved turn to success for its callers. */
            return RBIPC_ERR_TIMEOUT;
        }
        if (RBIPC_UNLIKELY(ring->is_soa)) {
            atomic_store_explicit(&ring->soa_seqs[idx], ticket + cap,
                                  memory_order_release);
        }
    }

    if (RBIPC_UNLIKELY(ring->is_cxl)) {
        rbipc_clwb(seq_ptr);
        if (ring->is_soa && !ring->is_trusted) {
            rbipc_clwb(&ring->soa_seqs[idx]);
        }
        rbipc_clwb_fence();
    }
    if (RBIPC_UNLIKELY(ring->is_wait_free)) {
        rbipc_waitfree_cooperative_help(ring);
    }

    rbipc_sync_fast_wake_fence();
    if (RBIPC_UNLIKELY(rbipc_sync_has_waiters(&hdr->write_waiters))) {
        if (rbipc_futex_wake_slot(seq_ptr, 1) <= 0) {
            rbipc_sync_wake_one(&hdr->write_futex_seq, &hdr->write_waiters);
        }
    }
    rbipc_reactor_signal(ring);

    /* Every released=false path above already returned RBIPC_ERR_TIMEOUT, so
     * reaching here implies a successful release (B-F10e: the ternary was
     * dead). */
    return RBIPC_OK;
}

/* ============================================================================
 * Convenience Single-Slot Copy I/O Routines
 * ============================================================================
 */

RBIPC_LEAF
int rbipc_write_timeout(rbipc_ring_t *RBIPC_RESTRICT ring,
                        const void *RBIPC_RESTRICT buf, uint32_t len,
                        uint64_t timeout_ns) {
    if (RBIPC_UNLIKELY(!ring || !buf)) {
        return RBIPC_ERR_INVAL;
    }

    for (;;) {
        void *slot_buf = nullptr;
        uint64_t ticket = 0;
        int rc = rbipc_reserve_write_timeout(ring, len, timeout_ns, &slot_buf,
                                             &ticket);
        if (RBIPC_UNLIKELY(rc == RBIPC_ERR_BUSY)) {
            /* Every turn of a claimed batch reservation was stolen by an
             * audit poisoner while this producer was preempted; retry the
             * reservation (each retry honors @p timeout_ns again). */
            continue;
        }
        if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
            return rc;
        }

        if (RBIPC_UNLIKELY(ring->is_wait_free)) {
            /* v3.1 wCQ wire-up (ROADMAP 20.6): the payload is staged into
             * the slot buffer, the pending WRITE turn is announced in the
             * help table, and the commit is attempted by this producer; a
             * peer rendering cooperative assistance completes the turn if
             * this producer is preempted. */
            rc = rbipc_waitfree_write_commit_help(ring, ticket, buf, len);
        } else {
            if (len > 0) {
                memcpy(slot_buf, buf, len);
            }
            rc = rbipc_commit_write(ring, ticket, len);
        }
        if (RBIPC_LIKELY(rc != RBIPC_ERR_BUSY)) {
            return rc;
        }
        /* The turn was stolen by an audit poisoner (ticket-hole healer or
         * dead-producer recovery) while this producer was preempted between
         * reservation and commit. The slot stays POISONED and consumers skip
         * the turn; re-deliver this message on a fresh reservation. Each
         * retry honors @p timeout_ns again via the reservation path. */
    }
}

RBIPC_LEAF
int rbipc_write(rbipc_ring_t *RBIPC_RESTRICT ring,
                const void *RBIPC_RESTRICT buf, uint32_t len) {
    return rbipc_write_timeout(ring, buf, len, UINT64_MAX);
}

RBIPC_LEAF
int rbipc_write_nonblock(rbipc_ring_t *RBIPC_RESTRICT ring,
                         const void *RBIPC_RESTRICT buf, uint32_t len) {
    return rbipc_write_timeout(ring, buf, len, 0);
}

RBIPC_LEAF
int rbipc_read_timeout(rbipc_ring_t *RBIPC_RESTRICT ring,
                       void *RBIPC_RESTRICT buf, uint32_t max_len,
                       uint32_t *RBIPC_RESTRICT out_len, uint64_t timeout_ns) {
    if (RBIPC_UNLIKELY(!ring || !buf)) {
        return RBIPC_ERR_INVAL;
    }

    const void *slot_buf = nullptr;
    uint32_t actual_len = 0;
    uint64_t ticket = 0;
    int rc = rbipc_read_acquire_timeout(ring, timeout_ns, &slot_buf,
                                        &actual_len, &ticket);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        /* RBIPC_ERR_POISONED exits are self-released by the acquire core. */
        return rc;
    }

    uint32_t copy_len = (actual_len < max_len) ? actual_len : max_len;
    if (copy_len > 0) {
        memcpy(buf, slot_buf, copy_len);
    }
    if (out_len) {
        *out_len = actual_len;
    }

    int rel_rc;
    if (RBIPC_UNLIKELY(ring->is_wait_free)) {
        /* v3.1 wCQ wire-up (ROADMAP 20.6): the payload copy above is
         * complete, so the pending release is announced in the help table
         * and attempted by this consumer; a peer rendering cooperative
         * assistance performs the release if this consumer is preempted. */
        rel_rc = rbipc_waitfree_read_release_help(ring, ticket);
    } else {
        rel_rc = rbipc_read_release(ring, ticket);
    }
    if (RBIPC_UNLIKELY(rel_rc != RBIPC_OK)) {
        return rel_rc;
    }
    if (RBIPC_UNLIKELY(actual_len > max_len)) {
        return RBIPC_ERR_OVERFLOW;
    }
    return RBIPC_OK;
}

RBIPC_LEAF
int rbipc_read(rbipc_ring_t *RBIPC_RESTRICT ring, void *RBIPC_RESTRICT buf,
               uint32_t max_len, uint32_t *RBIPC_RESTRICT out_len) {
    return rbipc_read_timeout(ring, buf, max_len, out_len, UINT64_MAX);
}

RBIPC_LEAF
int rbipc_read_nonblock(rbipc_ring_t *RBIPC_RESTRICT ring,
                        void *RBIPC_RESTRICT buf, uint32_t max_len,
                        uint32_t *RBIPC_RESTRICT out_len) {
    return rbipc_read_timeout(ring, buf, max_len, out_len, 0);
}
