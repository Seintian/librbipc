/**
 * @file rbipc_batch.c
 * @brief Implementation of B-Queue multi-message vector batching operations.
 *
 * @details Implements contiguous multi-slot reservations, commits,
 * acquisitions, and releases using SIMD vacancy/readiness scanning, dead-peer
 * auditing, and proportional futex dispatching.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc_batch.h"
#include "rbipc_arch.h"
#include "rbipc_attr.h"
#include "rbipc_audit.h"
#include "rbipc_internal.h"
#include "rbipc_io.h"
#include "rbipc_predicate.h"
#include "rbipc_reactor.h"
#include "rbipc_simd.h"
#include "rbipc_slot.h"
#include "rbipc_sync.h"
#include "rbipc_mpk.h"
#include "rbipc_cxl.h"
#include "rbipc_waitfree.h"

/**
 * @brief Populate reserved iovec descriptors and initialize slot ownership.
 *
 * @return Number of successfully marked slots. Slots stolen by the
 *         ticket-hole healer (mark CAS failure) are omitted and the
 *         descriptor array is compacted; callers must propagate the
 *         returned count as the effective reservation size.
 */
static uint32_t rbipc_batch_populate_reserved(
    rbipc_ring_t *RBIPC_RESTRICT ring, uint64_t t, uint32_t count,
    rbipc_iovec_t *RBIPC_RESTRICT iovecs) {
    const uint32_t slot_size = ring->cached_slot_size;
    const uint32_t effective_max_len =
        (ring->is_packed && slot_size > RBIPC_PACKED_MAX_LEN)
            ? RBIPC_PACKED_MAX_LEN
            : slot_size;
    rbipc_slot_t *slots = RBIPC_SLOTS(ring);
    pid_t my_pid = ring->cached_pid;

    if (RBIPC_UNLIKELY(ring->is_isolated)) {
        rbipc_mpk_allow_write(ring);
    }

    uint32_t marked = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t ticket_i = t + (uint64_t)i;
        uint32_t idx = rbipc_ring_slot_idx(ring, ticket_i);
        rbipc_slot_t *slot = &slots[idx];

        if (RBIPC_LIKELY(!ring->is_trusted)) {
            /* The descriptor word must still advertise this turn as
             * writable-unclaimed: a turn stolen by the ticket-hole healer
             * while the producer was preempted (healer poison + consumer
             * skip-release, or a wait-free helper's empty commit) has already
             * moved the word past this generation and can never be written.
             * Skip it; the reservation compacts around it and consumers skip
             * the poisoned turn. */
            const RBIPC_ATOMIC(uint64_t) *turn_seq =
                ring->is_soa ? &ring->soa_seqs[idx]
                             : (const RBIPC_ATOMIC(uint64_t) *)&slot->sequence;
            uint64_t word =
                atomic_load_explicit(turn_seq, memory_order_acquire);
            if (RBIPC_UNLIKELY(!rbipc_slot_turn_writable(word, ticket_i,
                                                         ring->is_packed))) {
                continue;
            }
            /* CAS EMPTY->RESERVED: a turn stolen by the ticket-hole healer
             * while the producer was preempted is detected here; the slot
             * stays POISONED (sequence already advanced, consumers skip the
             * turn) and is omitted from the reservation instead of being
             * written over. */
            if (RBIPC_UNLIKELY(!rbipc_slot_mark_reserved(slot, my_pid))) {
                continue;
            }
        }

        iovecs[marked].buf = rbipc_io_calc_slot_ptr(ring, ticket_i);
        iovecs[marked].ticket = ticket_i;
        iovecs[marked].max_len = effective_max_len;

        RBIPC_PREFETCH(iovecs[marked].buf, RBIPC_PREFETCH_WRITE,
                       RBIPC_PREFETCH_LOCALITY_HIGH);
        ++marked;
    }
    return marked;
    uint32_t next_idx = rbipc_ring_slot_idx(ring, t + (uint64_t)count);
    if (RBIPC_UNLIKELY(ring->is_soa)) {
        RBIPC_PREFETCH(&ring->soa_seqs[next_idx], RBIPC_PREFETCH_WRITE,
                       RBIPC_PREFETCH_LOCALITY_HIGH);
    } else {
        RBIPC_PREFETCH(&slots[next_idx], RBIPC_PREFETCH_WRITE,
                       RBIPC_PREFETCH_LOCALITY_HIGH);
    }
}

/**
 * @brief Populate acquired rovec descriptors and stamp consumer ownership.
 */
static void rbipc_batch_populate_acquired(
    const rbipc_ring_t *RBIPC_RESTRICT ring, uint64_t t, uint32_t count,
    rbipc_rovec_t *RBIPC_RESTRICT rovecs) {
    const uint32_t max_slot_size = ring->cached_slot_size;
    rbipc_slot_t *slots = RBIPC_SLOTS(ring);
    pid_t my_pid = ring->cached_pid;
    /* Consumer lease bookkeeping (M-a): trusted acquires must stamp the lease
     * too, or rbipc_revoke_expired_leases() is a silent no-op on trusted
     * rings. The stamp is skipped entirely (zero hot-path cost) when leases
     * are disabled. */
    uint64_t lease_timeout = atomic_load_explicit(&ring->hdr->lease_timeout_ns,
                                                  memory_order_relaxed);
    uint64_t lease_now_ts =
        RBIPC_UNLIKELY(lease_timeout > 0) ? rbipc_clock_monotonic_ns() : 0;

    if (RBIPC_UNLIKELY(ring->is_isolated)) {
        rbipc_mpk_allow_read(ring);
    }

    /* Microarchitectural Optimization: Loop Unswitching over descriptor format
     */
    if (ring->is_packed) {
        if (RBIPC_UNLIKELY(ring->is_soa && ring->is_trusted)) {
            const RBIPC_ATOMIC(uint64_t) *soa = ring->soa_seqs;
            for (uint32_t i = 0; i < count; ++i) {
                uint64_t ticket_i = t + (uint64_t)i;
                uint32_t idx = rbipc_ring_slot_idx(ring, ticket_i);
                rovecs[i].ticket = ticket_i;

                uint64_t packed =
                    atomic_load_explicit(&soa[idx], memory_order_acquire);
                uint32_t state = rbipc_slot_unpack_state(packed);
                uint32_t len = rbipc_slot_unpack_len(packed);
                if (RBIPC_UNLIKELY(lease_timeout > 0)) {
                    rbipc_slot_mark_acquired(&slots[idx], my_pid, lease_now_ts);
                }
                if (RBIPC_UNLIKELY(state == RBIPC_SLOT_POISONED ||
                                   len > max_slot_size)) {
                    rovecs[i].buf = nullptr;
                    rovecs[i].len = 0;
                } else {
                    rovecs[i].buf = rbipc_io_calc_slot_ptr(ring, ticket_i);
                    rovecs[i].len = len;
                    RBIPC_PREFETCH(rovecs[i].buf, RBIPC_PREFETCH_READ,
                                   RBIPC_PREFETCH_LOCALITY_HIGH);
                }
            }
        } else if (ring->is_trusted) {
            for (uint32_t i = 0; i < count; ++i) {
                uint64_t ticket_i = t + (uint64_t)i;
                uint32_t idx = rbipc_ring_slot_idx(ring, ticket_i);
                rbipc_slot_t *slot = &slots[idx];
                rovecs[i].ticket = ticket_i;

                uint64_t packed =
                    atomic_load_explicit(&slot->sequence, memory_order_acquire);
                uint32_t state = rbipc_slot_unpack_state(packed);
                uint32_t len = rbipc_slot_unpack_len(packed);
                if (RBIPC_UNLIKELY(lease_timeout > 0)) {
                    rbipc_slot_mark_acquired(slot, my_pid, lease_now_ts);
                }
                if (RBIPC_UNLIKELY(state == RBIPC_SLOT_POISONED ||
                                   len > max_slot_size)) {
                    rovecs[i].buf = nullptr;
                    rovecs[i].len = 0;
                } else {
                    rovecs[i].buf = rbipc_io_calc_slot_ptr(ring, ticket_i);
                    rovecs[i].len = len;
                    RBIPC_PREFETCH(rovecs[i].buf, RBIPC_PREFETCH_READ,
                                   RBIPC_PREFETCH_LOCALITY_HIGH);
                }
            }
        } else {
            for (uint32_t i = 0; i < count; ++i) {
                uint64_t ticket_i = t + (uint64_t)i;
                uint32_t idx = rbipc_ring_slot_idx(ring, ticket_i);
                rbipc_slot_t *slot = &slots[idx];
                rovecs[i].ticket = ticket_i;

                uint64_t packed =
                    atomic_load_explicit(&slot->sequence, memory_order_acquire);
                uint32_t state = rbipc_slot_unpack_state(packed);
                uint32_t len = rbipc_slot_unpack_len(packed);
                rbipc_slot_mark_acquired(slot, my_pid, lease_now_ts);
                if (RBIPC_UNLIKELY(state == RBIPC_SLOT_POISONED ||
                                   len > max_slot_size)) {
                    rovecs[i].buf = nullptr;
                    rovecs[i].len = 0;
                } else {
                    rovecs[i].buf = rbipc_io_calc_slot_ptr(ring, ticket_i);
                    rovecs[i].len = len;
                    RBIPC_PREFETCH(rovecs[i].buf, RBIPC_PREFETCH_READ,
                                   RBIPC_PREFETCH_LOCALITY_HIGH);
                }
            }
        }
    } else if (ring->is_trusted) {
        if (RBIPC_UNLIKELY(ring->is_soa)) {
            const RBIPC_ATOMIC(uint32_t) *soa_lens = ring->soa_lens;
            for (uint32_t i = 0; i < count; ++i) {
                uint64_t ticket_i = t + (uint64_t)i;
                uint32_t idx = rbipc_ring_slot_idx(ring, ticket_i);
                uint32_t len =
                    atomic_load_explicit(&soa_lens[idx], memory_order_acquire);
                rovecs[i].ticket = ticket_i;
                if (RBIPC_UNLIKELY(lease_timeout > 0)) {
                    rbipc_slot_mark_acquired(&slots[idx], my_pid, lease_now_ts);
                }
                if (RBIPC_UNLIKELY(len > max_slot_size)) {
                    rovecs[i].buf = nullptr;
                    rovecs[i].len = 0;
                } else {
                    rovecs[i].buf = rbipc_io_calc_slot_ptr(ring, ticket_i);
                    rovecs[i].len = len;
                    RBIPC_PREFETCH(rovecs[i].buf, RBIPC_PREFETCH_READ,
                                   RBIPC_PREFETCH_LOCALITY_HIGH);
                }
            }
        } else {
            for (uint32_t i = 0; i < count; ++i) {
                uint64_t ticket_i = t + (uint64_t)i;
                uint32_t idx = rbipc_ring_slot_idx(ring, ticket_i);
                rbipc_slot_t *slot = &slots[idx];
                uint32_t len =
                    atomic_load_explicit(&slot->len, memory_order_acquire);
                rovecs[i].ticket = ticket_i;
                if (RBIPC_UNLIKELY(lease_timeout > 0)) {
                    rbipc_slot_mark_acquired(slot, my_pid, lease_now_ts);
                }
                if (RBIPC_UNLIKELY(len > max_slot_size)) {
                    rovecs[i].buf = nullptr;
                    rovecs[i].len = 0;
                } else {
                    rovecs[i].buf = rbipc_io_calc_slot_ptr(ring, ticket_i);
                    rovecs[i].len = len;
                    RBIPC_PREFETCH(rovecs[i].buf, RBIPC_PREFETCH_READ,
                                   RBIPC_PREFETCH_LOCALITY_HIGH);
                }
            }
        }
    } else {
        for (uint32_t i = 0; i < count; ++i) {
            uint64_t ticket_i = t + (uint64_t)i;
            uint32_t idx = rbipc_ring_slot_idx(ring, ticket_i);
            rbipc_slot_t *slot = &slots[idx];
            rovecs[i].ticket = ticket_i;

            uint32_t state =
                atomic_load_explicit(&slot->state, memory_order_acquire);
            rbipc_slot_mark_acquired(slot, my_pid, lease_now_ts);
            if (RBIPC_LIKELY(rbipc_slot_state_is_committed(state))) {
                uint32_t len =
                    atomic_load_explicit(&slot->len, memory_order_acquire);
                if (RBIPC_UNLIKELY(len > max_slot_size)) {
                    rovecs[i].buf = nullptr;
                    rovecs[i].len = 0;
                } else {
                    rovecs[i].buf = rbipc_io_calc_slot_ptr(ring, ticket_i);
                    rovecs[i].len = len;
                    RBIPC_PREFETCH(rovecs[i].buf, RBIPC_PREFETCH_READ,
                                   RBIPC_PREFETCH_LOCALITY_HIGH);
                }
            } else {
                rovecs[i].buf = nullptr;
                rovecs[i].len = 0;
            }
        }
    }
    uint32_t next_idx = rbipc_ring_slot_idx(ring, t + (uint64_t)count);
    if (RBIPC_UNLIKELY(ring->is_soa)) {
        RBIPC_PREFETCH(&ring->soa_seqs[next_idx], RBIPC_PREFETCH_READ,
                       RBIPC_PREFETCH_LOCALITY_HIGH);
    } else {
        RBIPC_PREFETCH(&slots[next_idx], RBIPC_PREFETCH_READ,
                       RBIPC_PREFETCH_LOCALITY_HIGH);
    }
}

/**
 * @brief Validate that all written lengths do not exceed maximum slot capacity.
 */
static bool rbipc_batch_validate_lengths(uint32_t max_len, uint32_t count,
                                         const uint32_t *RBIPC_RESTRICT lens) {
    for (uint32_t i = 0; i < count; ++i) {
        if (RBIPC_UNLIKELY(lens[i] > max_len)) {
            return false;
        }
    }
    return true;
}

static bool rbipc_batch_validate_iovec_lengths(
    uint32_t max_len, uint32_t count,
    const rbipc_iovec_t *RBIPC_RESTRICT iovecs) {
    for (uint32_t i = 0; i < count; ++i) {
        if (RBIPC_UNLIKELY(iovecs[i].max_len > max_len)) {
            return false;
        }
    }
    return true;
}

/**
 * @brief Commit written payloads across a batch of slots (compile-time
 * specialized for either parallel ticket/length arrays or direct @ref
 * rbipc_iovec_t descriptors).
 */
RBIPC_INLINE int rbipc_batch_commit_slots_impl(
    rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t count, bool from_iovecs,
    const rbipc_iovec_t *RBIPC_RESTRICT iovecs,
    const uint64_t *RBIPC_RESTRICT tickets,
    const uint32_t *RBIPC_RESTRICT written_lens) {
    rbipc_slot_t *slots = RBIPC_SLOTS(ring);

    /* Microarchitectural Optimization: Loop Unswitching over descriptor format.
     * In packed mode, slot->sequence is the sole atomic word published per
     * slot, so a single coalesced release fence before the loop orders all
     * prior payload writes before every relaxed sequence store. In non-packed
     * modes, slot->len (and slot->state in Tier 1) are written inside the loop
     * before slot->sequence, so each sequence store MUST carry release
     * semantics to prevent weakly ordered architectures (ARM64/RISC-V) from
     * reordering sequence publication ahead of len/state. */
#if RBIPC_TSAN_ENABLED
#define RBIPC_BATCH_SEQ_STORE_ORDER memory_order_release
#else
#define RBIPC_BATCH_SEQ_STORE_ORDER memory_order_relaxed
#endif

    if (ring->is_packed) {
#if !RBIPC_TSAN_ENABLED
        atomic_thread_fence(memory_order_release);
#endif
        if (RBIPC_UNLIKELY(ring->is_soa && ring->is_trusted)) {
            RBIPC_ATOMIC(uint64_t) *soa = ring->soa_seqs;
            for (uint32_t i = 0; i < count; ++i) {
                uint64_t ticket = from_iovecs ? iovecs[i].ticket : tickets[i];
                uint32_t wlen =
                    from_iovecs ? iovecs[i].max_len : written_lens[i];
                uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
                uint64_t packed =
                    rbipc_slot_pack(ticket + 1, wlen, RBIPC_SLOT_COMMITTED);
                atomic_store_explicit(&soa[idx], packed,
                                      RBIPC_BATCH_SEQ_STORE_ORDER);
            }
        } else if (RBIPC_UNLIKELY(ring->is_soa)) {
            RBIPC_ATOMIC(uint64_t) *soa = ring->soa_seqs;
            for (uint32_t i = 0; i < count; ++i) {
                uint64_t ticket = from_iovecs ? iovecs[i].ticket : tickets[i];
                uint32_t wlen =
                    from_iovecs ? iovecs[i].max_len : written_lens[i];
                uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
                uint64_t packed =
                    rbipc_slot_pack(ticket + 1, wlen, RBIPC_SLOT_COMMITTED);
                atomic_store_explicit(&slots[idx].sequence, packed,
                                      RBIPC_BATCH_SEQ_STORE_ORDER);
                atomic_store_explicit(&soa[idx], packed, memory_order_release);
            }
        } else if (ring->is_trusted) {
            for (uint32_t i = 0; i < count; ++i) {
                uint64_t ticket = from_iovecs ? iovecs[i].ticket : tickets[i];
                uint32_t wlen =
                    from_iovecs ? iovecs[i].max_len : written_lens[i];
                uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
                uint64_t packed =
                    rbipc_slot_pack(ticket + 1, wlen, RBIPC_SLOT_COMMITTED);
                atomic_store_explicit(&slots[idx].sequence, packed,
                                      RBIPC_BATCH_SEQ_STORE_ORDER);
            }
        } else {
            /* Untrusted packed: the sequence-word CAS is the commit
             * linearization point against the packed poisoner
             * (rbipc_slot_poison_packed CASes the same word); never publish
             * over a poison. The pre-commit word is deterministic
             * pack(ticket, 0, EMPTY) because the previous release normalized
             * the len bits to 0. */
            for (uint32_t i = 0; i < count; ++i) {
                uint64_t ticket = from_iovecs ? iovecs[i].ticket : tickets[i];
                uint32_t wlen =
                    from_iovecs ? iovecs[i].max_len : written_lens[i];
                uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
                if (RBIPC_UNLIKELY(
                        !rbipc_slot_commit_packed(&slots[idx], ticket, wlen))) {
                    /* Poisoned turn: abort (poison) the not-yet-committed
                     * tail so consumers never wait on its sequence, then
                     * report the lost slots. */
                    for (uint32_t j = i + 1; j < count; ++j) {
                        (void)rbipc_abort_write(
                            ring, from_iovecs ? iovecs[j].ticket : tickets[j]);
                    }
                    return RBIPC_ERR_BUSY;
                }
            }
        }
    } else if (ring->is_trusted) {
        if (RBIPC_UNLIKELY(ring->is_soa)) {
            RBIPC_ATOMIC(uint64_t) *soa = ring->soa_seqs;
            RBIPC_ATOMIC(uint32_t) *soa_lens = ring->soa_lens;
            for (uint32_t i = 0; i < count; ++i) {
                uint64_t ticket = from_iovecs ? iovecs[i].ticket : tickets[i];
                uint32_t wlen =
                    from_iovecs ? iovecs[i].max_len : written_lens[i];
                uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
                atomic_store_explicit(&soa_lens[idx], wlen,
                                      memory_order_relaxed);
            }
#if !RBIPC_TSAN_ENABLED
            atomic_thread_fence(memory_order_release);
#endif
            for (uint32_t i = 0; i < count; ++i) {
                uint64_t ticket = from_iovecs ? iovecs[i].ticket : tickets[i];
                uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
                atomic_store_explicit(&soa[idx], ticket + 1,
                                      RBIPC_BATCH_SEQ_STORE_ORDER);
            }
        } else {
            for (uint32_t i = 0; i < count; ++i) {
                uint64_t ticket = from_iovecs ? iovecs[i].ticket : tickets[i];
                uint32_t wlen =
                    from_iovecs ? iovecs[i].max_len : written_lens[i];
                uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
                rbipc_slot_t *slot = &slots[idx];
                atomic_store_explicit(&slot->len, wlen, memory_order_relaxed);
                atomic_store_explicit(&slot->sequence, ticket + 1,
                                      memory_order_release);
            }
        }
    } else {
        for (uint32_t i = 0; i < count; ++i) {
            uint64_t ticket = from_iovecs ? iovecs[i].ticket : tickets[i];
            uint32_t wlen = from_iovecs ? iovecs[i].max_len : written_lens[i];
            uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
            rbipc_slot_t *slot = &slots[idx];
            /* ->COMMITTED CAS: never publish over an audit poison. */
            if (RBIPC_UNLIKELY(!rbipc_slot_commit(slot, ticket, wlen))) {
                /* Poisoned turn: abort (poison) the not-yet-committed tail so
                 * consumers never wait on its sequence, then report the lost
                 * slots. */
                for (uint32_t j = i + 1; j < count; ++j) {
                    (void)rbipc_abort_write(
                        ring, from_iovecs ? iovecs[j].ticket : tickets[j]);
                }
                return RBIPC_ERR_BUSY;
            }
            if (RBIPC_UNLIKELY(ring->is_soa)) {
                atomic_store_explicit(&ring->soa_seqs[idx], ticket + 1,
                                      memory_order_release);
            }
        }
    }

    if (RBIPC_UNLIKELY(ring->is_cxl)) {
        for (uint32_t i = 0; i < count; ++i) {
            uint64_t ticket = from_iovecs ? iovecs[i].ticket : tickets[i];
            uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
            if (ring->is_soa && ring->is_trusted && !ring->is_packed) {
                rbipc_clwb(&ring->soa_lens[idx]);
            }
            rbipc_clwb(rbipc_ring_seq_ptr(ring, idx));
            if (ring->is_soa && !ring->is_trusted) {
                rbipc_clwb(&ring->soa_seqs[idx]);
            }
        }
        rbipc_clwb_fence();
    }
    return RBIPC_OK;
}

/**
 * @brief Clear slot ownership metadata when recycling a consumed slot.
 */
RBIPC_INLINE void rbipc_batch_clear_slot_fields(rbipc_slot_t *slot) {
    atomic_store_explicit(&slot->state, RBIPC_SLOT_EMPTY, memory_order_relaxed);
    atomic_store_explicit(&slot->producer_pid, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->consumer_pid, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->acquire_timestamp_ns, 0, memory_order_relaxed);
}

/**
 * @brief Release consumed read slots across a batch (compile-time specialized
 * for either ticket arrays or direct @ref rbipc_rovec_t descriptors).
 */
RBIPC_INLINE int rbipc_batch_release_slots_impl(
    rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t count, bool from_rovecs,
    const rbipc_rovec_t *RBIPC_RESTRICT rovecs,
    const uint64_t *RBIPC_RESTRICT tickets) {
    rbipc_shm_header_t *hdr = ring->hdr;
    const uint32_t cap = ring->cached_capacity;
    rbipc_slot_t *slots = RBIPC_SLOTS(ring);
    pid_t my_pid =
        (atomic_load_explicit(&hdr->lease_timeout_ns, memory_order_relaxed) > 0)
            ? ring->cached_pid
            : 0;
    int rc = RBIPC_OK;

    /* Microarchitectural Optimization: Loop Unswitching over descriptor format.
     * In packed and trusted modes, slot->sequence is the sole store per slot,
     * so a coalesced pre-loop release fence orders all prior payload reads
     * before recycling. In Tier 1 zero-trust mode, metadata fields are cleared
     * inside the loop and consumer_pid is claimed atomically via CAS to prevent
     * TOCTOU double-release against rbipc_audit_revoke_expired_leases(), so
     * slot->sequence MUST use memory_order_release. */
    if (ring->is_packed && ring->is_trusted) {
#if !RBIPC_TSAN_ENABLED
        atomic_thread_fence(memory_order_release);
#endif
        if (RBIPC_UNLIKELY(ring->is_soa)) {
            RBIPC_ATOMIC(uint64_t) *soa = ring->soa_seqs;
            for (uint32_t i = 0; i < count; ++i) {
                uint64_t ticket = from_rovecs ? rovecs[i].ticket : tickets[i];
                uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
                /* Clear consumer lease bookkeeping (populated by
                 * mark_acquired even on trusted rings) so released slots
                 * never carry stale live leases. */
                atomic_store_explicit(&slots[idx].consumer_pid, 0,
                                      memory_order_relaxed);
                atomic_store_explicit(&slots[idx].acquire_timestamp_ns, 0,
                                      memory_order_relaxed);
                uint64_t next_packed = rbipc_slot_pack(ticket + (uint64_t)cap,
                                                       0, RBIPC_SLOT_EMPTY);
                atomic_store_explicit(&soa[idx], next_packed,
                                      RBIPC_BATCH_SEQ_STORE_ORDER);
            }
        } else {
            for (uint32_t i = 0; i < count; ++i) {
                uint64_t ticket = from_rovecs ? rovecs[i].ticket : tickets[i];
                uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
                atomic_store_explicit(&slots[idx].consumer_pid, 0,
                                      memory_order_relaxed);
                atomic_store_explicit(&slots[idx].acquire_timestamp_ns, 0,
                                      memory_order_relaxed);
                uint64_t next_packed = rbipc_slot_pack(ticket + (uint64_t)cap,
                                                       0, RBIPC_SLOT_EMPTY);
                atomic_store_explicit(&slots[idx].sequence, next_packed,
                                      RBIPC_BATCH_SEQ_STORE_ORDER);
            }
        }
    } else if (ring->is_packed) {
        for (uint32_t i = 0; i < count; ++i) {
            uint64_t ticket = from_rovecs ? rovecs[i].ticket : tickets[i];
            uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
            rbipc_slot_t *slot = &slots[idx];
            /* Release-side ownership proof (BUG-6): the packed word must
             * still carry the committed turn ticket + 1; a stale or double
             * release fails closed instead of rewinding a recycled turn. */
            uint64_t cur =
                atomic_load_explicit(&slot->sequence, memory_order_acquire);
            if (rbipc_slot_unpack_seq(cur) !=
                ((ticket + 1ULL) & RBIPC_PACKED_SEQ_TURN_MASK)) {
                rc = RBIPC_ERR_TIMEOUT;
                continue;
            }
            if (my_pid > 0) {
                uint32_t expected_cpid = (uint32_t)my_pid;
                if (!atomic_compare_exchange_strong_explicit(
                        &slot->consumer_pid, &expected_cpid, 0,
                        memory_order_acq_rel, memory_order_relaxed)) {
                    rc = RBIPC_ERR_TIMEOUT;
                    continue;
                }
                atomic_store_explicit(&slot->acquire_timestamp_ns, 0,
                                      memory_order_relaxed);
            } else {
                atomic_store_explicit(&slot->consumer_pid, 0,
                                      memory_order_relaxed);
                atomic_store_explicit(&slot->acquire_timestamp_ns, 0,
                                      memory_order_relaxed);
            }
            /* Clear producer ownership too: stale state=RESERVED plus a stale
             * dead producer_pid would let the audit's dead-producer recovery
             * falsely poison the next turn of this slot (that path has no
             * grace period). */
            atomic_store_explicit(&slot->state, RBIPC_SLOT_EMPTY,
                                  memory_order_relaxed);
            atomic_store_explicit(&slot->producer_pid, 0, memory_order_relaxed);
            uint64_t next_packed =
                rbipc_slot_pack(ticket + (uint64_t)cap, 0, RBIPC_SLOT_EMPTY);
            if (!atomic_compare_exchange_strong_explicit(
                    &slot->sequence, &cur, next_packed, memory_order_release,
                    memory_order_acquire)) {
                rc = RBIPC_ERR_TIMEOUT;
                continue;
            }
            if (RBIPC_UNLIKELY(ring->is_soa)) {
                atomic_store_explicit(&ring->soa_seqs[idx], next_packed,
                                      memory_order_release);
            }
        }
    } else if (ring->is_trusted) {
#if !RBIPC_TSAN_ENABLED
        atomic_thread_fence(memory_order_release);
#endif
        if (RBIPC_UNLIKELY(ring->is_soa)) {
            RBIPC_ATOMIC(uint64_t) *soa = ring->soa_seqs;
            for (uint32_t i = 0; i < count; ++i) {
                uint64_t ticket = from_rovecs ? rovecs[i].ticket : tickets[i];
                uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
                atomic_store_explicit(&slots[idx].consumer_pid, 0,
                                      memory_order_relaxed);
                atomic_store_explicit(&slots[idx].acquire_timestamp_ns, 0,
                                      memory_order_relaxed);
                atomic_store_explicit(&soa[idx], ticket + cap,
                                      RBIPC_BATCH_SEQ_STORE_ORDER);
            }
        } else {
            for (uint32_t i = 0; i < count; ++i) {
                uint64_t ticket = from_rovecs ? rovecs[i].ticket : tickets[i];
                uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
                atomic_store_explicit(&slots[idx].consumer_pid, 0,
                                      memory_order_relaxed);
                atomic_store_explicit(&slots[idx].acquire_timestamp_ns, 0,
                                      memory_order_relaxed);
                atomic_store_explicit(&slots[idx].sequence, ticket + cap,
                                      RBIPC_BATCH_SEQ_STORE_ORDER);
            }
        }
    } else {
        for (uint32_t i = 0; i < count; ++i) {
            uint64_t ticket = from_rovecs ? rovecs[i].ticket : tickets[i];
            uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
            rbipc_slot_t *slot = &slots[idx];
            /* Release-side ownership proof (BUG-6): the sequence must still
             * carry the committed value ticket + 1; a stale or double
             * release fails closed instead of rewinding a recycled turn. */
            uint64_t cur =
                atomic_load_explicit(&slot->sequence, memory_order_acquire);
            if (cur != ticket + 1ULL) {
                rc = RBIPC_ERR_TIMEOUT;
                continue;
            }
            if (my_pid > 0) {
                uint32_t expected_cpid = (uint32_t)my_pid;
                if (!atomic_compare_exchange_strong_explicit(
                        &slot->consumer_pid, &expected_cpid, 0,
                        memory_order_acq_rel, memory_order_relaxed)) {
                    rc = RBIPC_ERR_TIMEOUT;
                    continue;
                }
                atomic_store_explicit(&slot->state, RBIPC_SLOT_EMPTY,
                                      memory_order_relaxed);
                atomic_store_explicit(&slot->producer_pid, 0,
                                      memory_order_relaxed);
                atomic_store_explicit(&slot->acquire_timestamp_ns, 0,
                                      memory_order_relaxed);
            } else {
                rbipc_batch_clear_slot_fields(slot);
            }
            if (!atomic_compare_exchange_strong_explicit(
                    &slot->sequence, &cur, ticket + (uint64_t)cap,
                    memory_order_release, memory_order_relaxed)) {
                rc = RBIPC_ERR_TIMEOUT;
                continue;
            }
            if (RBIPC_UNLIKELY(ring->is_soa)) {
                atomic_store_explicit(&ring->soa_seqs[idx],
                                      ticket + (uint64_t)cap,
                                      memory_order_release);
            }
        }
    }

    if (RBIPC_UNLIKELY(ring->is_cxl)) {
        for (uint32_t i = 0; i < count; ++i) {
            uint64_t ticket = from_rovecs ? rovecs[i].ticket : tickets[i];
            uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
            rbipc_clwb(rbipc_ring_seq_ptr(ring, idx));
            if (ring->is_soa && !ring->is_trusted) {
                rbipc_clwb(&ring->soa_seqs[idx]);
            }
        }
        rbipc_clwb_fence();
    }

    return rc;
}

typedef struct {
    const rbipc_shm_header_t *hdr;
    const RBIPC_ATOMIC(uint64_t) * seq_ptr;
    uint64_t ticket;
    bool is_packed;
} rbipc_batch_hw_pred_ctx_t;

static bool rbipc_batch_pred_vacant(void *arg) {
    const rbipc_batch_hw_pred_ctx_t *ctx =
        (const rbipc_batch_hw_pred_ctx_t *)arg;
    uint64_t seq = atomic_load_explicit(ctx->seq_ptr, memory_order_acquire);
    return rbipc_slot_is_vacant_any(seq, ctx->ticket, ctx->is_packed) ||
           rbipc_ring_is_shutdown(ctx->hdr);
}

static bool rbipc_batch_pred_ready(void *arg) {
    const rbipc_batch_hw_pred_ctx_t *ctx =
        (const rbipc_batch_hw_pred_ctx_t *)arg;
    uint64_t seq = atomic_load_explicit(ctx->seq_ptr, memory_order_acquire);
    return rbipc_slot_is_ready_any(seq, ctx->ticket, ctx->is_packed) ||
           rbipc_ring_is_drained_on_shutdown(ctx->hdr, ctx->ticket);
}

RBIPC_INLINE uint32_t rbipc_batch_scan_vacant(const rbipc_ring_t *ring,
                                              const rbipc_slot_t *slots,
                                              uint64_t t, uint32_t count) {
    if (RBIPC_UNLIKELY(ring->remap_shift_hi > 0U)) {
        uint32_t n = 0;
        for (; n < count; ++n) {
            if (n + 4U < count) {
                uint32_t pf_idx =
                    rbipc_ring_slot_idx(ring, t + (uint64_t)(n + 4U));
                const void *pf_ptr =
                    ring->is_soa ? (const void *)&ring->soa_seqs[pf_idx]
                                 : (const void *)&slots[pf_idx].sequence;
                RBIPC_PREFETCH(pf_ptr, RBIPC_PREFETCH_READ,
                               RBIPC_PREFETCH_LOCALITY_HIGH);
            }
            uint64_t ticket = t + (uint64_t)n;
            uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
            const RBIPC_ATOMIC(uint64_t) *seq_ptr =
                ring->is_soa ? &ring->soa_seqs[idx] : &slots[idx].sequence;
            uint64_t seq = atomic_load_explicit(seq_ptr, memory_order_acquire);
            if (!rbipc_slot_is_vacant_any(seq, ticket, ring->is_packed)) {
                break;
            }
        }
        return n;
    }
    if (RBIPC_UNLIKELY(ring->is_soa)) {
        return rbipc_simd_scan_soa_slots(ring->soa_seqs,
                                         ring->cached_capacity_mask, t, count,
                                         0, ring->is_packed);
    }
    return rbipc_simd_scan_vacant_slots_ex(slots, ring->cached_capacity_mask, t,
                                           count, ring->is_packed);
}

RBIPC_INLINE uint32_t rbipc_batch_scan_ready(const rbipc_ring_t *ring,
                                             const rbipc_slot_t *slots,
                                             uint64_t t, uint32_t count) {
    if (RBIPC_UNLIKELY(ring->remap_shift_hi > 0U)) {
        uint32_t n = 0;
        for (; n < count; ++n) {
            if (n + 4U < count) {
                uint32_t pf_idx =
                    rbipc_ring_slot_idx(ring, t + (uint64_t)(n + 4U));
                const void *pf_ptr =
                    ring->is_soa ? (const void *)&ring->soa_seqs[pf_idx]
                                 : (const void *)&slots[pf_idx].sequence;
                RBIPC_PREFETCH(pf_ptr, RBIPC_PREFETCH_READ,
                               RBIPC_PREFETCH_LOCALITY_HIGH);
            }
            uint64_t ticket = t + (uint64_t)n;
            uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
            const RBIPC_ATOMIC(uint64_t) *seq_ptr =
                ring->is_soa ? &ring->soa_seqs[idx] : &slots[idx].sequence;
            uint64_t seq = atomic_load_explicit(seq_ptr, memory_order_acquire);
            if (!rbipc_slot_is_ready_any(seq, ticket, ring->is_packed)) {
                break;
            }
        }
        return n;
    }
    if (RBIPC_UNLIKELY(ring->is_soa)) {
        return rbipc_simd_scan_soa_slots(ring->soa_seqs,
                                         ring->cached_capacity_mask, t, count,
                                         1, ring->is_packed);
    }
    return rbipc_simd_scan_ready_slots_ex(slots, ring->cached_capacity_mask, t,
                                          count, ring->is_packed);
}

RBIPC_LEAF
int rbipc_reserve_write_batch_timeout(rbipc_ring_t *RBIPC_RESTRICT ring,
                                      uint32_t count, uint64_t timeout_ns,
                                      rbipc_iovec_t *RBIPC_RESTRICT iovecs,
                                      uint32_t *RBIPC_RESTRICT out_reserved) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr || !iovecs || !out_reserved ||
                       count == 0)) {
        return RBIPC_ERR_INVAL;
    }

    rbipc_shm_header_t *hdr = ring->hdr;
    const uint32_t cap = ring->cached_capacity;
    if (count > cap) {
        count = cap;
    }

    rbipc_sync_state_t sync_state;
    rbipc_sync_state_init(&sync_state, timeout_ns);

    rbipc_slot_t *slots = RBIPC_SLOTS(ring);

retry_claim:
    /* Bounded FAA Fast Path for Unbounded Blocking Batch Writes (Nikolaev SCQ
     * Pattern): when shadow bounds confirm >= count free slots, claim the full
     * batch via a single FAA (eliminating MPMC CAS retry storms), then confirm
     * slot vacancy via one SIMD scan. */
    if (RBIPC_LIKELY(timeout_ns == UINT64_MAX)) {
        if (RBIPC_UNLIKELY(rbipc_ring_is_shutdown(hdr))) {
            return RBIPC_ERR_SHUTDOWN;
        }
        uint64_t wt =
            atomic_load_explicit(&hdr->write_ticket, memory_order_relaxed);
        rbipc_tls_shadow_t *shadow = rbipc_io_tls_shadow(ring);
        uint64_t rt = shadow->cached_read_ticket;
        if (RBIPC_UNLIKELY(wt + (uint64_t)count > rt + (uint64_t)cap)) {
            rt = atomic_load_explicit(&hdr->read_ticket, memory_order_relaxed);
            shadow->cached_read_ticket = rt;
        }
        if (RBIPC_LIKELY(wt + (uint64_t)count <= rt + (uint64_t)cap)) {
            uint64_t claimed = atomic_fetch_add_explicit(
                &hdr->write_ticket, (uint64_t)count, memory_order_acq_rel);
            uint32_t ready = 0;
            /* Turns whose descriptor word already moved past this generation
             * while this producer was preempted (ticket-hole healer poison +
             * consumer skip-release, or a wait-free helper's empty commit):
             * they can never be written again, consumers skip them via the
             * poison, and the reservation compacts around them. */
            uint32_t lost = 0;
            while (ready + lost < count) {
                ready += rbipc_batch_scan_vacant(
                    ring, slots, claimed + (uint64_t)(ready + lost),
                    count - ready - lost);
                if (RBIPC_LIKELY(ready + lost == count)) {
                    break;
                }
                if (RBIPC_UNLIKELY(rbipc_ring_is_shutdown(hdr))) {
                    for (uint32_t j = 0; j < ready + lost; ++j) {
                        (void)rbipc_abort_write(ring, claimed + (uint64_t)j);
                    }
                    return RBIPC_ERR_SHUTDOWN;
                }
                uint64_t wait_t = claimed + (uint64_t)(ready + lost);
                if (RBIPC_UNLIKELY(
                        !ring->is_trusted &&
                        rbipc_slot_turn_stolen(
                            atomic_load_explicit(
                                ring->is_soa
                                    ? &ring->soa_seqs[rbipc_ring_slot_idx(
                                          ring, wait_t)]
                                    : &slots[rbipc_ring_slot_idx(ring, wait_t)]
                                           .sequence,
                                memory_order_acquire),
                            wait_t, ring->is_packed))) {
                    /* Turn stolen while this producer was preempted: exclude
                     * it from the reservation and re-scan from the next
                     * turn. Waiting for its vacancy would spin forever (the
                     * word never returns to this generation). */
                    ++lost;
                    continue;
                }
                if (RBIPC_UNLIKELY(ring->is_wait_free)) {
                    rbipc_waitfree_cooperative_help(ring);
                }
                if (!ring->is_trusted) {
                    rbipc_audit_recover_dead_consumer_range_ex(
                        hdr, slots, ring->is_soa ? ring->soa_seqs : nullptr,
                        wait_t, count - ready - lost, ring->cached_capacity);
                    uint32_t rec = rbipc_batch_scan_vacant(
                        ring, slots, wait_t, count - ready - lost);
                    if (rec > 0) {
                        ready += rec;
                        continue;
                    }
                }
                if (rbipc_ring_wait_policy(ring) & RBIPC_WAIT_ADAPTIVE) {
                    uint32_t spin_budget = rbipc_sync_spin_count();
                    for (uint32_t spin = 0; spin < spin_budget; ++spin) {
                        rbipc_cpu_pause();
                        uint32_t rec = rbipc_batch_scan_vacant(
                            ring, slots, wait_t, count - ready - lost);
                        if (rec > 0 ||
                            RBIPC_UNLIKELY(rbipc_ring_is_shutdown(hdr))) {
                            ready += rec;
                            break;
                        }
                    }
                    if (ready + lost == count) {
                        break;
                    }
                    if (RBIPC_UNLIKELY(rbipc_ring_is_shutdown(hdr))) {
                        continue;
                    }
                    if (claimed + (uint64_t)(ready + lost) != wait_t) {
                        continue;
                    }
                }
                if ((rbipc_ring_wait_policy(ring) & RBIPC_WAIT_ADAPTIVE) ||
                    (rbipc_ring_wait_policy(ring) & RBIPC_WAIT_HW_MONITOR)) {
                    if (rbipc_cpu_has_waitpkg() || rbipc_cpu_has_wfxt()) {
                        bool is_adapt = (rbipc_ring_wait_policy(ring) &
                                         RBIPC_WAIT_ADAPTIVE) != 0U;
                        uint32_t substate = is_adapt ? 1U : 0U;
                        uint64_t hw_timeout =
                            is_adapt ? RBIPC_HW_WAIT_ADAPTIVE_TIMEOUT_NS
                                     : RBIPC_HW_WAIT_TIMEOUT_NS;
                        const RBIPC_ATOMIC(uint64_t) *seq_ptr =
                            rbipc_ring_seq_ptr(
                                ring, rbipc_ring_slot_idx(ring, wait_t));
                        rbipc_batch_hw_pred_ctx_t hw_ctx = {
                            .hdr = hdr,
                            .seq_ptr = seq_ptr,
                            .ticket = wait_t,
                            .is_packed = ring->is_packed,
                        };
                        int hw_rc = rbipc_sync_hardware_wait_substate(
                            seq_ptr, hw_timeout, rbipc_batch_pred_vacant,
                            &hw_ctx, substate);
                        if (hw_rc == RBIPC_OK ||
                            RBIPC_UNLIKELY(rbipc_ring_is_shutdown(hdr))) {
                            continue;
                        }
                        uint32_t rec = rbipc_batch_scan_vacant(
                            ring, slots, wait_t, count - ready - lost);
                        if (rec > 0) {
                            ready += rec;
                            continue;
                        }
                    }
                }
                rbipc_sync_register_waiter(&hdr->write_waiters);
                uint32_t expected_fseq = atomic_load_explicit(
                    &hdr->write_futex_seq, memory_order_acquire);
                uint32_t rec = rbipc_batch_scan_vacant(ring, slots, wait_t,
                                                       count - ready - lost);
                if (rec > 0 || RBIPC_UNLIKELY(rbipc_ring_is_shutdown(hdr))) {
                    rbipc_sync_deregister_waiter(&hdr->write_waiters);
                    ready += rec;
                    continue;
                }
                int wrc = rbipc_sync_wait_registered_val_or_shutdown(
                    &sync_state, &hdr->write_futex_seq, expected_fseq,
                    &hdr->write_waiters, &hdr->shutdown_flag);
                if (RBIPC_UNLIKELY(wrc != 0)) {
                    for (uint32_t j = 0; j < ready + lost; ++j) {
                        (void)rbipc_abort_write(ring, claimed + (uint64_t)j);
                    }
                    return wrc;
                }
            }
            uint32_t marked =
                rbipc_batch_populate_reserved(ring, claimed, count, iovecs);
            if (RBIPC_UNLIKELY(marked == 0)) {
                /* Every claimed turn was stolen by an audit poisoner while
                 * this producer was preempted between the ticket claim and
                 * the mark: the hole-heal grace elapsed on the unmarked
                 * turns (heal poisons only state==EMPTY turns, so a mark
                 * that won is never stolen). The slots are POISONED and
                 * skipped by consumers. Re-claim fresh tickets and
                 * re-populate instead of reporting a fatal reservation
                 * loss: callers treat reserve errors as fatal (dropped
                 * messages strand consumers waiting for turns that will
                 * never be committed), and the single-write paths already
                 * retry RBIPC_ERR_BUSY internally. */
                goto retry_claim;
            }
            *out_reserved = marked;
            return RBIPC_OK;
        }
    }

    uint64_t t = atomic_load_explicit(&hdr->write_ticket, memory_order_relaxed);

    for (;;) {
        if (RBIPC_UNLIKELY(rbipc_ring_is_shutdown(hdr))) {
            return RBIPC_ERR_SHUTDOWN;
        }

        uint32_t avail = rbipc_batch_scan_vacant(ring, slots, t, count);
        if (avail > 0) {
            if (rbipc_io_try_claim_write_ticket(hdr, &t, avail)) {
                uint32_t marked =
                    rbipc_batch_populate_reserved(ring, t, avail, iovecs);
                if (RBIPC_UNLIKELY(marked == 0)) {
                    if (RBIPC_UNLIKELY(rbipc_sync_is_expired(
                            &sync_state, rbipc_clock_monotonic_ns()))) {
                        return (timeout_ns == 0) ? RBIPC_ERR_FULL
                                                 : RBIPC_ERR_TIMEOUT;
                    }
                    continue;
                }
                *out_reserved = marked;
                return RBIPC_OK;
            }
            if (RBIPC_UNLIKELY(rbipc_sync_is_expired(
                    &sync_state, rbipc_clock_monotonic_ns()))) {
                return (timeout_ns == 0) ? RBIPC_ERR_FULL : RBIPC_ERR_TIMEOUT;
            }
            rbipc_cpu_pause();
        } else {
            /* Reload write_ticket before concluding the ring is full: another
             * producer may have already claimed t and advanced write_ticket,
             * leaving t stale. */
            uint64_t cur_t =
                atomic_load_explicit(&hdr->write_ticket, memory_order_relaxed);
            if (cur_t != t) {
                t = cur_t;
                rbipc_cpu_pause();
                continue;
            }
            if (RBIPC_UNLIKELY(timeout_ns == 0)) {
                return RBIPC_ERR_FULL;
            }
            if (RBIPC_UNLIKELY(ring->is_wait_free)) {
                rbipc_waitfree_cooperative_help(ring);
            }
            if (!ring->is_trusted) {
                rbipc_audit_recover_dead_consumer_range_ex(
                    hdr, slots, ring->is_soa ? ring->soa_seqs : nullptr, t,
                    count, ring->cached_capacity);
                avail = rbipc_batch_scan_vacant(ring, slots, t, count);
                if (avail > 0) {
                    continue;
                }
            }
            if (ring && (rbipc_ring_wait_policy(ring) & RBIPC_WAIT_ADAPTIVE)) {
                uint32_t spin_budget = rbipc_sync_spin_count();
                for (uint32_t spin = 0; spin < spin_budget; ++spin) {
                    rbipc_cpu_pause();
                    avail = rbipc_batch_scan_vacant(ring, slots, t, count);
                    if (avail > 0 ||
                        RBIPC_UNLIKELY(rbipc_ring_is_shutdown(hdr))) {
                        break;
                    }
                }
                if (avail > 0) {
                    continue;
                }
            }

            /* Tier 1: Hardware-assisted monitor-wait (WAITPKG / WFET) */
            if (ring &&
                ((rbipc_ring_wait_policy(ring) & RBIPC_WAIT_ADAPTIVE) ||
                 (rbipc_ring_wait_policy(ring) & RBIPC_WAIT_HW_MONITOR))) {
                if (rbipc_cpu_has_waitpkg() || rbipc_cpu_has_wfxt()) {
                    bool is_adapt = (rbipc_ring_wait_policy(ring) &
                                     RBIPC_WAIT_ADAPTIVE) != 0U;
                    uint32_t substate = is_adapt ? 1U : 0U;
                    uint64_t hw_timeout =
                        is_adapt ? RBIPC_HW_WAIT_ADAPTIVE_TIMEOUT_NS
                                 : RBIPC_HW_WAIT_TIMEOUT_NS;
                    const RBIPC_ATOMIC(uint64_t) *seq_ptr =
                        rbipc_ring_seq_ptr(ring, rbipc_ring_slot_idx(ring, t));
                    rbipc_batch_hw_pred_ctx_t hw_ctx = {
                        .hdr = hdr,
                        .seq_ptr = seq_ptr,
                        .ticket = t,
                        .is_packed = ring->is_packed,
                    };
                    int hw_rc = rbipc_sync_hardware_wait_substate(
                        seq_ptr, hw_timeout, rbipc_batch_pred_vacant, &hw_ctx,
                        substate);
                    if (hw_rc == RBIPC_OK ||
                        RBIPC_UNLIKELY(rbipc_ring_is_shutdown(hdr))) {
                        continue;
                    }
                    avail = rbipc_batch_scan_vacant(ring, slots, t, count);
                    if (avail > 0) {
                        continue;
                    }
                }
            }

            rbipc_sync_register_waiter(&hdr->write_waiters);
            /* Snapshot futex_seq BEFORE re-scanning slots so any wake arriving
             * between the scan and futex_wait causes immediate EAGAIN instead
             * of a 20 ms lost-wakeup stall. */
            uint32_t expected_fseq = atomic_load_explicit(&hdr->write_futex_seq,
                                                          memory_order_acquire);
            if (!ring->is_trusted) {
                rbipc_audit_recover_dead_consumer_range_ex(
                    hdr, slots, ring->is_soa ? ring->soa_seqs : nullptr, t,
                    count, ring->cached_capacity);
            }
            avail = rbipc_batch_scan_vacant(ring, slots, t, count);
            if (avail > 0 || RBIPC_UNLIKELY(rbipc_ring_is_shutdown(hdr))) {
                rbipc_sync_deregister_waiter(&hdr->write_waiters);
                continue;
            }
            int rc = rbipc_sync_wait_registered_val_or_shutdown(
                &sync_state, &hdr->write_futex_seq, expected_fseq,
                &hdr->write_waiters, &hdr->shutdown_flag);
            if (RBIPC_UNLIKELY(rc != 0)) {
                return rc;
            }
            t = atomic_load_explicit(&hdr->write_ticket, memory_order_relaxed);
        }
    }
}

RBIPC_LEAF
int rbipc_reserve_write_batch(rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t count,
                              rbipc_iovec_t *RBIPC_RESTRICT iovecs,
                              uint32_t *RBIPC_RESTRICT out_reserved) {
    return rbipc_reserve_write_batch_timeout(ring, count, UINT64_MAX, iovecs,
                                             out_reserved);
}

RBIPC_LEAF
int rbipc_reserve_write_batch_nonblock(rbipc_ring_t *RBIPC_RESTRICT ring,
                                       uint32_t count,
                                       rbipc_iovec_t *RBIPC_RESTRICT iovecs,
                                       uint32_t *RBIPC_RESTRICT out_reserved) {
    return rbipc_reserve_write_batch_timeout(ring, count, 0, iovecs,
                                             out_reserved);
}

RBIPC_INLINE void rbipc_batch_commit_finalize(rbipc_ring_t *RBIPC_RESTRICT ring,
                                              uint32_t count) {
    rbipc_shm_header_t *hdr = ring->hdr;
    if (RBIPC_UNLIKELY(ring->is_isolated)) {
        rbipc_mpk_deny_write(ring);
    }
    if (RBIPC_UNLIKELY(ring->is_wait_free)) {
        rbipc_waitfree_cooperative_help(ring);
    }

    rbipc_sync_fast_wake_fence();
    if (RBIPC_UNLIKELY(rbipc_sync_has_waiters(&hdr->futex_waiters))) {
        rbipc_sync_wake_n(&hdr->futex_seq, &hdr->futex_waiters, count);
    }
    rbipc_reactor_signal(ring);
}

RBIPC_LEAF
int rbipc_commit_write_batch(rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t count,
                             const uint64_t *RBIPC_RESTRICT tickets,
                             const uint32_t *RBIPC_RESTRICT written_lens) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr || !tickets || !written_lens ||
                       count == 0)) {
        return RBIPC_ERR_INVAL;
    }

    uint32_t cached_slot = ring->cached_slot_size;
    uint32_t max_len = ring->is_packed ? ((cached_slot < RBIPC_PACKED_MAX_LEN)
                                              ? cached_slot
                                              : RBIPC_PACKED_MAX_LEN)
                                       : cached_slot;
    if (RBIPC_UNLIKELY(
            !rbipc_batch_validate_lengths(max_len, count, written_lens))) {
        return RBIPC_ERR_INVAL;
    }

    int rc = rbipc_batch_commit_slots_impl(ring, count, false, nullptr, tickets,
                                           written_lens);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        return rc;
    }
    rbipc_batch_commit_finalize(ring, count);
    return RBIPC_OK;
}

RBIPC_LEAF
int rbipc_commit_write_iovecs(rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t count,
                              const rbipc_iovec_t *RBIPC_RESTRICT iovecs) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr || !iovecs || count == 0)) {
        return RBIPC_ERR_INVAL;
    }

    uint32_t cached_slot = ring->cached_slot_size;
    uint32_t max_len = ring->is_packed ? ((cached_slot < RBIPC_PACKED_MAX_LEN)
                                              ? cached_slot
                                              : RBIPC_PACKED_MAX_LEN)
                                       : cached_slot;
    if (RBIPC_UNLIKELY(
            !rbipc_batch_validate_iovec_lengths(max_len, count, iovecs))) {
        return RBIPC_ERR_INVAL;
    }

    int rc = rbipc_batch_commit_slots_impl(ring, count, true, iovecs, nullptr,
                                           nullptr);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        return rc;
    }
    rbipc_batch_commit_finalize(ring, count);
    return RBIPC_OK;
}

RBIPC_LEAF
int rbipc_abort_write_batch(rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t count,
                            const rbipc_iovec_t *RBIPC_RESTRICT iovecs) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr || !iovecs || count == 0)) {
        return RBIPC_ERR_INVAL;
    }

    rbipc_shm_header_t *hdr = ring->hdr;
    rbipc_slot_t *slots = RBIPC_SLOTS(ring);
    uint32_t aborted_count = 0;

    for (uint32_t i = 0; i < count; ++i) {
        uint64_t ticket = iovecs[i].ticket;
        uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
        rbipc_slot_t *slot = &slots[idx];
        bool aborted = false;

        if (RBIPC_UNLIKELY(ring->is_trusted && !ring->is_packed)) {
            RBIPC_ATOMIC(uint64_t) *seq_ptr = rbipc_ring_seq_ptr(ring, idx);
            uint64_t expected = ticket;
            if (atomic_load_explicit(seq_ptr, memory_order_acquire) ==
                expected) {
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
            uint64_t poisoned =
                rbipc_slot_pack(ticket + 1, 0, RBIPC_SLOT_POISONED);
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

        if (aborted) {
            aborted_count++;
            if (RBIPC_UNLIKELY(ring->is_cxl)) {
                if (ring->is_soa && ring->is_trusted && !ring->is_packed) {
                    rbipc_clwb(&ring->soa_lens[idx]);
                }
                rbipc_clwb(rbipc_ring_seq_ptr(ring, idx));
                if (ring->is_soa && !ring->is_trusted) {
                    rbipc_clwb(&ring->soa_seqs[idx]);
                }
            }
        }
    }

    if (RBIPC_UNLIKELY(ring->is_cxl) && aborted_count > 0) {
        rbipc_clwb_fence();
    }
    if (RBIPC_UNLIKELY(ring->is_isolated)) {
        rbipc_mpk_deny_write(ring);
    }
    if (RBIPC_UNLIKELY(ring->is_wait_free)) {
        rbipc_waitfree_cooperative_help(ring);
    }

    if (aborted_count > 0) {
        atomic_fetch_add_explicit(&hdr->poisoned_slots_count, aborted_count,
                                  memory_order_relaxed);
        rbipc_sync_fast_wake_fence();
        if (RBIPC_UNLIKELY(rbipc_sync_has_waiters(&hdr->futex_waiters))) {
            rbipc_sync_wake_n(&hdr->futex_seq, &hdr->futex_waiters,
                              aborted_count);
        }
        rbipc_reactor_signal(ring);
    }

    return (aborted_count == count) ? RBIPC_OK : RBIPC_ERR_BUSY;
}

RBIPC_LEAF
int rbipc_read_acquire_batch_timeout(rbipc_ring_t *RBIPC_RESTRICT ring,
                                     uint32_t count, uint64_t timeout_ns,
                                     rbipc_rovec_t *RBIPC_RESTRICT rovecs,
                                     uint32_t *RBIPC_RESTRICT out_acquired) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr || !rovecs || !out_acquired ||
                       count == 0)) {
        return RBIPC_ERR_INVAL;
    }

    rbipc_shm_header_t *hdr = ring->hdr;
    if (count > ring->cached_capacity) {
        count = ring->cached_capacity;
    }

    uint64_t t = atomic_load_explicit(&hdr->read_ticket, memory_order_relaxed);

    rbipc_sync_state_t sync_state;
    rbipc_sync_state_init(&sync_state, timeout_ns);

    rbipc_slot_t *slots = RBIPC_SLOTS(ring);

    for (;;) {
        uint32_t avail = rbipc_batch_scan_ready(ring, slots, t, count);
        if (avail > 0) {
            if (rbipc_io_try_claim_read_ticket(hdr, &t, avail)) {
                rbipc_batch_populate_acquired(ring, t, avail, rovecs);
                *out_acquired = avail;
                return RBIPC_OK;
            }
            if (RBIPC_UNLIKELY(rbipc_sync_is_expired(
                    &sync_state, rbipc_clock_monotonic_ns()))) {
                return (timeout_ns == 0) ? RBIPC_ERR_EMPTY : RBIPC_ERR_TIMEOUT;
            }
            rbipc_cpu_pause();
        } else {
            /* Reload read_ticket before concluding the ring is empty: another
             * consumer may have already claimed t and advanced read_ticket. */
            uint64_t cur_t =
                atomic_load_explicit(&hdr->read_ticket, memory_order_relaxed);
            if (cur_t != t) {
                t = cur_t;
                rbipc_cpu_pause();
                continue;
            }
            if (RBIPC_UNLIKELY(rbipc_ring_is_drained_on_shutdown(hdr, t))) {
                return RBIPC_ERR_SHUTDOWN;
            }
            if (RBIPC_UNLIKELY(timeout_ns == 0)) {
                return RBIPC_ERR_EMPTY;
            }
            if (RBIPC_UNLIKELY(ring->is_wait_free)) {
                rbipc_waitfree_cooperative_help(ring);
            }
            if (!ring->is_trusted) {
                rbipc_audit_recover_dead_producer_range_ex(
                    hdr, slots, ring->is_soa ? ring->soa_seqs : nullptr, t,
                    count, ring->cached_capacity);
                avail = rbipc_batch_scan_ready(ring, slots, t, count);
                if (avail > 0) {
                    continue;
                }
            }
            if (ring && (rbipc_ring_wait_policy(ring) & RBIPC_WAIT_ADAPTIVE)) {
                uint32_t spin_budget = rbipc_sync_spin_count();
                for (uint32_t spin = 0; spin < spin_budget; ++spin) {
                    rbipc_cpu_pause();
                    avail = rbipc_batch_scan_ready(ring, slots, t, count);
                    if (avail > 0 ||
                        RBIPC_UNLIKELY(
                            rbipc_ring_is_drained_on_shutdown(hdr, t))) {
                        break;
                    }
                }
                if (avail > 0) {
                    continue;
                }
            }

            /* Tier 1: Hardware-assisted monitor-wait (WAITPKG / WFET) */
            if (ring &&
                ((rbipc_ring_wait_policy(ring) & RBIPC_WAIT_ADAPTIVE) ||
                 (rbipc_ring_wait_policy(ring) & RBIPC_WAIT_HW_MONITOR))) {
                if (rbipc_cpu_has_waitpkg() || rbipc_cpu_has_wfxt()) {
                    bool is_adapt = (rbipc_ring_wait_policy(ring) &
                                     RBIPC_WAIT_ADAPTIVE) != 0U;
                    uint32_t substate = is_adapt ? 1U : 0U;
                    uint64_t hw_timeout =
                        is_adapt ? RBIPC_HW_WAIT_ADAPTIVE_TIMEOUT_NS
                                 : RBIPC_HW_WAIT_TIMEOUT_NS;
                    const RBIPC_ATOMIC(uint64_t) *seq_ptr =
                        rbipc_ring_seq_ptr(ring, rbipc_ring_slot_idx(ring, t));
                    rbipc_batch_hw_pred_ctx_t hw_ctx = {
                        .hdr = hdr,
                        .seq_ptr = seq_ptr,
                        .ticket = t,
                        .is_packed = ring->is_packed,
                    };
                    int hw_rc = rbipc_sync_hardware_wait_substate(
                        seq_ptr, hw_timeout, rbipc_batch_pred_ready, &hw_ctx,
                        substate);
                    if (hw_rc == RBIPC_OK ||
                        RBIPC_UNLIKELY(
                            rbipc_ring_is_drained_on_shutdown(hdr, t))) {
                        continue;
                    }
                    avail = rbipc_batch_scan_ready(ring, slots, t, count);
                    if (avail > 0) {
                        continue;
                    }
                }
            }

            rbipc_sync_register_waiter(&hdr->futex_waiters);
            uint32_t expected_fseq =
                atomic_load_explicit(&hdr->futex_seq, memory_order_acquire);
            if (!ring->is_trusted) {
                rbipc_audit_recover_dead_producer_range_ex(
                    hdr, slots, ring->is_soa ? ring->soa_seqs : nullptr, t,
                    count, ring->cached_capacity);
            }
            avail = rbipc_batch_scan_ready(ring, slots, t, count);
            if (avail > 0 ||
                RBIPC_UNLIKELY(rbipc_ring_is_drained_on_shutdown(hdr, t))) {
                rbipc_sync_deregister_waiter(&hdr->futex_waiters);
                continue;
            }
            int rc = rbipc_sync_wait_registered_val_or_shutdown(
                &sync_state, &hdr->futex_seq, expected_fseq,
                &hdr->futex_waiters, &hdr->shutdown_flag);
            if (RBIPC_UNLIKELY(rc != 0)) {
                return rc;
            }

            /* Unified ticket-hole audit & healing */
            if (!ring->is_trusted) {
                uint32_t idx_t = rbipc_ring_slot_idx(ring, t);
                rbipc_slot_t *slot_t = &slots[idx_t];
                rbipc_audit_check_and_heal_ticket_hole_ex(
                    hdr, slot_t,
                    ring->is_soa ? &ring->soa_seqs[idx_t] : nullptr, t,
                    &sync_state);
            }

            t = atomic_load_explicit(&hdr->read_ticket, memory_order_relaxed);
        }
    }
}

RBIPC_LEAF
int rbipc_read_acquire_batch(rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t count,
                             rbipc_rovec_t *RBIPC_RESTRICT rovecs,
                             uint32_t *RBIPC_RESTRICT out_acquired) {
    return rbipc_read_acquire_batch_timeout(ring, count, UINT64_MAX, rovecs,
                                            out_acquired);
}

RBIPC_LEAF
int rbipc_read_acquire_batch_nonblock(rbipc_ring_t *RBIPC_RESTRICT ring,
                                      uint32_t count,
                                      rbipc_rovec_t *RBIPC_RESTRICT rovecs,
                                      uint32_t *RBIPC_RESTRICT out_acquired) {
    return rbipc_read_acquire_batch_timeout(ring, count, 0, rovecs,
                                            out_acquired);
}

RBIPC_INLINE void rbipc_batch_release_finalize(
    rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t count) {
    rbipc_shm_header_t *hdr = ring->hdr;
    if (RBIPC_UNLIKELY(ring->is_wait_free)) {
        rbipc_waitfree_cooperative_help(ring);
    }

    rbipc_sync_fast_wake_fence();
    if (RBIPC_UNLIKELY(rbipc_sync_has_waiters(&hdr->write_waiters))) {
        rbipc_sync_wake_n(&hdr->write_futex_seq, &hdr->write_waiters, count);
    }
    rbipc_reactor_signal(ring);
}

RBIPC_LEAF
int rbipc_read_release_batch(rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t count,
                             const uint64_t *RBIPC_RESTRICT tickets) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr || !tickets || count == 0)) {
        return RBIPC_ERR_INVAL;
    }

    int rc =
        rbipc_batch_release_slots_impl(ring, count, false, nullptr, tickets);
    rbipc_batch_release_finalize(ring, count);
    return rc;
}

RBIPC_LEAF
int rbipc_read_release_rovecs(rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t count,
                              const rbipc_rovec_t *RBIPC_RESTRICT rovecs) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr || !rovecs || count == 0)) {
        return RBIPC_ERR_INVAL;
    }

    int rc = rbipc_batch_release_slots_impl(ring, count, true, rovecs, nullptr);
    rbipc_batch_release_finalize(ring, count);
    return rc;
}
