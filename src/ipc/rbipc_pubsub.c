/**
 * @file rbipc_pubsub.c
 * @brief Implementation of 1-to-N multicast publish-subscribe engine.
 *
 * @details Implements non-destructive multi-subscriber topic message
 * distribution over lock-free ring buffers using independent cursor position
 * tracking, streaming writes, and passive futex synchronization.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc_arch.h"
#include "rbipc_audit.h"
#include "rbipc_cxl.h"
#include "rbipc_internal.h"
#include "rbipc_io.h"
#include "rbipc_mpk.h"
#include "rbipc_predicate.h"
#include "rbipc_pubsub.h"
#include "rbipc_reactor.h"
#include "rbipc_slot.h"
#include "rbipc_stream.h"
#include "rbipc_sync.h"

#include <stdlib.h>

struct rbipc_sub {
    rbipc_ring_t *ring; /**< Attached ring buffer handle. */
    uint64_t cursor;    /**< Subscriber's independent topic read cursor. */
    /* Ticket-hole heal tracking (BUG-7): first-seen timestamp of the stale
     * in-progress hole at the subscriber's cursor, for the audit grace
     * period before the subscriber poisons it. Zero = no hole being tracked. */
    uint64_t hole_first_seen_ns;
};

/* ============================================================================
 * Internal Atomic Publisher and Subscriber Helpers
 * ============================================================================
 */

/**
 * @brief Invalidate a slot's sequence word BEFORE writing payload bytes so
 *        concurrent seqlock readers (`rbipc_sub_validate` /
 * `rbipc_sub_read_copy`) reliably detect in-progress wrap-around overwrites.
 */
RBIPC_INLINE void rbipc_pubsub_mark_in_progress(rbipc_ring_t *ring,
                                                rbipc_slot_t *slot,
                                                uint32_t idx, uint64_t ticket) {
    atomic_store_explicit(&slot->consumer_pid, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->acquire_timestamp_ns, 0, memory_order_relaxed);
    /* Blind RESERVED mark: pubsub correctness is anchored in the seqlock
     * sequence word (the in-progress store below), not in the Tier-1 state
     * field - subscribers overwrite-wrap slots whose state is COMMITTED from
     * the previous turn, and the publisher is the single writer per ticket
     * turn. rbipc_slot_mark_reserving (not the CAS-based mark_reserved) is
     * required here. */
    rbipc_slot_mark_reserving(slot, ring->cached_pid);

    uint64_t in_prog = ring->is_packed
                           ? rbipc_slot_pack(ticket, 0, RBIPC_SLOT_RESERVED)
                           : ticket;
    RBIPC_ATOMIC(uint64_t) *seq_ptr = rbipc_ring_seq_ptr(ring, idx);
    atomic_store_explicit(seq_ptr, in_prog, memory_order_release);
    if (RBIPC_UNLIKELY(ring->is_soa && !ring->is_trusted)) {
        atomic_store_explicit(&ring->soa_seqs[idx], in_prog,
                              memory_order_release);
    }
    /* Seqlock Store-Store barrier: ensure the in-progress sequence marker is
     * globally visible before subsequent payload writes on weak architectures
     * (ARM64/RISC-V). */
    rbipc_thread_fence(memory_order_release);
}

/**
 * @brief Flush payload cache lines to CXL fabric prior to publishing sequence.
 */
RBIPC_INLINE void rbipc_pubsub_cxl_flush_payload(const void *slot_ptr,
                                                 uint32_t len) {
    const char *p = (const char *)slot_ptr;
    for (size_t off = 0; off < (size_t)len; off += RBIPC_CACHE_LINE) {
        rbipc_clwb(p + off);
    }
}

/**
 * @brief Publish a committed or poisoned PubSub slot sequence, honoring
 *        packed, SoA (`soa_seqs`/`soa_lens`), and CXL modes.
 *
 * @details The publish is validated with a CAS from this reservation's
 * in-progress sequence word (BUG-8): a publisher that stalled longer than the
 * ring capacity is overtaken by later publishers that overwrite-wrap the
 * slot; publishing blindly would regress the seqlock sequence word to a
 * stale turn and break every subscriber's validation. On CAS failure the
 * slot belongs to a newer turn and the stale reservation is discarded.
 *
 * @return true if the turn was published; false if the slot was overtaken by
 * a later publisher while this reservation was in flight.
 */
RBIPC_INLINE bool rbipc_pubsub_publish_slot(rbipc_ring_t *ring,
                                            rbipc_slot_t *slot, uint32_t idx,
                                            uint64_t ticket, uint32_t len,
                                            bool is_poisoned) {
    uint32_t state = is_poisoned ? RBIPC_SLOT_POISONED : RBIPC_SLOT_COMMITTED;
    bool is_packed = ring->is_packed;
    uint64_t pub_word =
        is_packed
            ? rbipc_slot_pack(ticket + 1ULL, is_poisoned ? 0U : len, state)
            : (ticket + 1ULL);
    uint64_t in_prog =
        is_packed ? rbipc_slot_pack(ticket, 0, RBIPC_SLOT_RESERVED) : ticket;

    RBIPC_ATOMIC(uint64_t) *seq_ptr = rbipc_ring_seq_ptr(ring, idx);
    uint64_t cur = atomic_load_explicit(seq_ptr, memory_order_acquire);
    if (RBIPC_UNLIKELY(cur != in_prog)) {
        /* Overtaken while stalled (common path: no stores at all). */
        return false;
    }
    if (!is_packed) {
        atomic_store_explicit(rbipc_ring_len_ptr(ring, idx),
                              is_poisoned ? 0U : len, memory_order_relaxed);
    }
    /* Store slot->state in packed mode too: packed sequence words carry the
     * consumer-visible state, but the audit engine's heal fallback and
     * dead-producer recovery also read the Tier-1 field; leaving it at the
     * mark's RESERVED forever would pair a stale dead producer_pid with
     * state=RESERVED on later turns (false-poison window). */
    atomic_store_explicit(&slot->state, state, memory_order_relaxed);
    /* The CAS is the publish linearization point: it arbitrates against an
     * overtaking publisher's in-progress mark on the seqlock word (the
     * pubsub arbiter), so a stale commit/abort can never regress the word.
     * The release ordering publishes the len/state stores above. */
    if (!atomic_compare_exchange_strong_explicit(seq_ptr, &cur, pub_word,
                                                 memory_order_release,
                                                 memory_order_acquire)) {
        return false;
    }
    if (RBIPC_UNLIKELY(ring->is_soa && !ring->is_trusted)) {
        atomic_store_explicit(&ring->soa_seqs[idx], pub_word,
                              memory_order_release);
    }
    return true;
}

/**
 * @brief Atomically writes payload, commits slot state, and publishes sequence
 * turn.
 *
 * @return true if the turn was published; false if the slot was overtaken by
 * a later publisher while this reservation was in flight (BUG-8 CAS guard).
 */
static bool rbipc_pubsub_commit_slot_payload(rbipc_ring_t *ring,
                                             uint64_t ticket, const void *buf,
                                             uint32_t len) {
    uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
    rbipc_slot_t *slot = &RBIPC_SLOTS(ring)[idx];

    rbipc_pubsub_mark_in_progress(ring, slot, idx, ticket);

    void *slot_ptr = rbipc_io_calc_slot_ptr(ring, ticket);
    rbipc_stream_copy_auto(slot_ptr, buf, len);
    if (RBIPC_UNLIKELY(ring->is_cxl)) {
        rbipc_pubsub_cxl_flush_payload(slot_ptr, len);
        rbipc_clwb_fence();
    }

    return rbipc_pubsub_publish_slot(ring, slot, idx, ticket, len, false);
}

/**
 * @brief Subscriber slow-path crash recovery for a stalled turn (BUG-7).
 *
 * @details PubSub publishers never run the audit engine, so a publisher that
 * dies between the write-ticket FAA and the commit freezes its turn:
 * subscribers poll @c RBIPC_ERR_EMPTY forever. Invoked from the subscriber
 * slow path (turn not ready while @c cursor < head), it heals the two death
 * windows:
 *
 *  - <b>In-progress mark by a dead publisher</b> (word turn == cursor):
 *    delegated to @c rbipc_audit_recover_dead_producer_ex, which poisons the
 *    turn only when the owning pid is provably dead (pidfd-based, no grace
 *    period — a live slow publisher is never disturbed).
 *  - <b>Stale hole</b> (publisher died between the FAA and the in-progress
 *    mark; the word still carries a previous generation's value): poisoned
 *    after @ref RBIPC_TICKET_HOLE_GRACE_NS, arbitrated with a CAS on the
 *    seqlock word itself (the pubsub arbiter) so a live publisher's blind
 *    in-progress mark or commit can never be clobbered by a stale
 *    observation.
 *
 * @param[in,out] ring   Ring buffer handle.
 * @param[in,out] sub    Subscriber (owns the hole grace timestamp).
 * @param[in,out] slot   Slot descriptor at the subscriber's cursor.
 * @param[in]     idx    Slot index at the subscriber's cursor.
 * @param[in]     seq    Observed sequence word of the stalled turn.
 *
 * @return true if the turn was healed (poisoned) and the caller should
 *         re-evaluate it; false if the turn must keep waiting.
 */
static bool rbipc_pubsub_heal_stalled_turn(rbipc_ring_t *ring, rbipc_sub_t *sub,
                                           rbipc_slot_t *slot, uint32_t idx,
                                           uint64_t seq) {
    bool is_packed = ring->is_packed;
    uint64_t turn = is_packed ? rbipc_slot_unpack_seq(seq) : seq;
    uint64_t masked_cursor =
        is_packed ? (sub->cursor & RBIPC_PACKED_SEQ_TURN_MASK) : sub->cursor;

    if (turn == masked_cursor) {
        /* In-progress mark: recover only when the owning publisher is dead. */
        return rbipc_audit_recover_dead_producer_ex(
            ring->hdr, slot, sub->cursor,
            (ring->is_soa && !ring->is_trusted) ? &ring->soa_seqs[idx]
                                                : nullptr);
    }
    if (turn == rbipc_slot_ticket_masked(sub->cursor + 1, is_packed)) {
        return false; /* ready or poisoned — the ready path handles it */
    }

    /* Stale hole: the publisher died between the ticket FAA and the
     * in-progress mark. Honor the audit hole-heal grace before poisoning so
     * a publisher merely preempted inside that (few-instruction) window is
     * not punished. */
    uint64_t now = rbipc_clock_monotonic_ns();
    if (sub->hole_first_seen_ns == 0) {
        sub->hole_first_seen_ns = now;
        return false;
    }
    if (now - sub->hole_first_seen_ns < RBIPC_TICKET_HOLE_GRACE_NS) {
        return false;
    }
    sub->hole_first_seen_ns = 0;

    RBIPC_ATOMIC(uint64_t) *seq_ptr = rbipc_ring_seq_ptr(ring, idx);
    uint64_t poisoned_word =
        is_packed ? rbipc_slot_pack(masked_cursor + 1, 0, RBIPC_SLOT_POISONED)
                  : (sub->cursor + 1ULL);
    if (is_packed) {
        uint64_t expected = seq;
        if (!atomic_compare_exchange_strong_explicit(
                seq_ptr, &expected, poisoned_word, memory_order_release,
                memory_order_acquire)) {
            return false;
        }
    } else {
        /* Tier-1 state first: a not-ready word never reads state, so the
         * transient (state=POISONED, stale word) window is invisible; the
         * word CAS then publishes the skip atomically. A concurrent live
         * publisher's blind mark overwrites both afterwards (self-healing). */
        atomic_store_explicit(&slot->state, RBIPC_SLOT_POISONED,
                              memory_order_relaxed);
        uint64_t expected = seq;
        if (!atomic_compare_exchange_strong_explicit(
                seq_ptr, &expected, poisoned_word, memory_order_release,
                memory_order_acquire)) {
            return false;
        }
    }
    if (RBIPC_UNLIKELY(ring->is_soa && !ring->is_trusted)) {
        atomic_store_explicit(&ring->soa_seqs[idx], poisoned_word,
                              memory_order_release);
    }
    atomic_fetch_add_explicit(&ring->hdr->poisoned_slots_count, 1,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&ring->hdr->ticket_holes_healed, 1,
                              memory_order_relaxed);
    rbipc_thread_fence(memory_order_seq_cst);
    rbipc_sync_wake_all(&ring->hdr->futex_seq, &ring->hdr->futex_waiters);
    return true;
}

/**
 * @brief Clamp subscriber read cursor to prevent reading overwritten history
 * beyond ring capacity.
 */
RBIPC_INLINE bool rbipc_sub_clamp_cursor(rbipc_sub_t *sub, uint64_t head,
                                         uint32_t cap) {
    if (RBIPC_UNLIKELY(head > cap && sub->cursor < (head - cap))) {
        sub->cursor = head - cap;
        return true;
    }
    return false;
}

/**
 * @brief Extract slot state and payload length honoring the packed descriptor
 * layout.
 */
RBIPC_INLINE void rbipc_sub_slot_state_and_len(const rbipc_ring_t *ring,
                                               const rbipc_slot_t *slot,
                                               uint32_t idx, uint64_t seq,
                                               uint32_t *state, uint32_t *len) {
    if (ring->is_packed) {
        *state = rbipc_slot_unpack_state(seq);
        *len = rbipc_slot_unpack_len(seq);
    } else {
        *state = atomic_load_explicit(&slot->state, memory_order_acquire);
        *len = atomic_load_explicit(rbipc_ring_len_ptr(ring, idx),
                                    memory_order_acquire);
    }
}

/* ============================================================================
 * Public Publisher API Surface
 * ============================================================================
 */

RBIPC_LEAF
int rbipc_publish_reserve(rbipc_ring_t *ring, uint32_t len, void **out_buf,
                          uint64_t *out_ticket) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr || !out_buf || !out_ticket)) {
        return RBIPC_ERR_INVAL;
    }
    rbipc_shm_header_t *hdr = ring->hdr;
    if (RBIPC_UNLIKELY(len > ring->cached_slot_size)) {
        return RBIPC_ERR_INVAL;
    }
    if (RBIPC_UNLIKELY(ring->is_packed && len > RBIPC_PACKED_MAX_LEN)) {
        return RBIPC_ERR_INVAL;
    }

    uint64_t ticket =
        atomic_fetch_add_explicit(&hdr->write_ticket, 1, memory_order_relaxed);
    uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
    rbipc_slot_t *slot = &RBIPC_SLOTS(ring)[idx];

    rbipc_pubsub_mark_in_progress(ring, slot, idx, ticket);
    if (RBIPC_UNLIKELY(ring->is_isolated)) {
        rbipc_mpk_allow_write(ring);
    }

    *out_buf = rbipc_io_calc_slot_ptr(ring, ticket);
    *out_ticket = ticket;
    return RBIPC_OK;
}

/**
 * @brief Wake blocked subscribers and signal the reactor after a publish.
 * @details Shared by the commit, abort, and batch publish tails: issues a
 *          release fence, wakes any futex waiters, then signals the reactor
 *          eventfd so poll-based subscribers observe the new data.
 */
static void rbipc_pubsub_signal_waiters(rbipc_shm_header_t *hdr,
                                        rbipc_ring_t *ring) {
    rbipc_sync_fast_wake_fence();
    if (RBIPC_UNLIKELY(rbipc_sync_has_waiters(&hdr->futex_waiters))) {
        rbipc_sync_wake_all(&hdr->futex_seq, &hdr->futex_waiters);
    }
    rbipc_reactor_signal(ring);
}

RBIPC_LEAF
int rbipc_publish_commit(rbipc_ring_t *ring, uint64_t ticket, uint32_t len) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr)) {
        return RBIPC_ERR_INVAL;
    }
    rbipc_shm_header_t *hdr = ring->hdr;
    if (RBIPC_UNLIKELY(len > ring->cached_slot_size ||
                       (ring->is_packed && len > RBIPC_PACKED_MAX_LEN))) {
        /* Caller error after a successful reserve (M-h): restore the MPK
         * write-deny latch the reserve opened so the isolated write window
         * never outlives this call. Deny is depth-counted and a no-op when
         * the window is closed. */
        if (RBIPC_UNLIKELY(ring->is_isolated)) {
            rbipc_mpk_deny_write(ring);
        }
        return RBIPC_ERR_INVAL;
    }

    uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
    rbipc_slot_t *slot = &RBIPC_SLOTS(ring)[idx];

    if (RBIPC_UNLIKELY(ring->is_cxl)) {
        rbipc_pubsub_cxl_flush_payload(rbipc_io_calc_slot_ptr(ring, ticket),
                                       len);
        rbipc_clwb_fence();
    }
    if (RBIPC_UNLIKELY(
            !rbipc_pubsub_publish_slot(ring, slot, idx, ticket, len, false))) {
        /* The slot was overwrite-wrapped by a later publisher while this
         * reservation was stalled (BUG-8): the stale turn is discarded
         * instead of regressing the seqlock word. Restore the MPK write-deny
         * latch before reporting. */
        if (RBIPC_UNLIKELY(ring->is_isolated)) {
            rbipc_mpk_deny_write(ring);
        }
        return RBIPC_ERR_BUSY;
    }
    if (RBIPC_UNLIKELY(ring->is_cxl)) {
        /* M-j: flush the consumer-visible length for every ring variant
         * (soa_lens on trusted-SoA, slot->len otherwise) and the Tier-1
         * state field — previously only trusted-SoA lengths were flushed,
         * leaving state/len unpersisted after recovery on the other
         * variants. */
        if (!ring->is_packed) {
            rbipc_clwb(rbipc_ring_len_ptr(ring, idx));
        }
        rbipc_clwb(&slot->state);
        rbipc_clwb(rbipc_ring_seq_ptr(ring, idx));
        if (ring->is_soa && !ring->is_trusted) {
            rbipc_clwb(&ring->soa_seqs[idx]);
        }
        rbipc_clwb(&hdr->write_ticket);
        rbipc_clwb_fence();
    }
    if (RBIPC_UNLIKELY(ring->is_isolated)) {
        rbipc_mpk_deny_write(ring);
    }

    rbipc_pubsub_signal_waiters(hdr, ring);

    return RBIPC_OK;
}

RBIPC_LEAF
int rbipc_publish_abort(rbipc_ring_t *ring, uint64_t ticket) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr)) {
        return RBIPC_ERR_INVAL;
    }
    rbipc_shm_header_t *hdr = ring->hdr;
    uint32_t idx = rbipc_ring_slot_idx(ring, ticket);
    rbipc_slot_t *slot = &RBIPC_SLOTS(ring)[idx];

    /* PubSub subscribers never advance slot->sequence via read_release, so
     * after wrap-around slot->sequence holds (ticket - cap + 1) or ticket
     * (marked in-progress by publish_reserve). Publish the poisoned turn so
     * waiting subscribers never deadlock — but only if this reservation
     * still owns the slot (BUG-8 CAS guard): an overtaken stale abort must
     * not regress the seqlock word. */
    if (RBIPC_UNLIKELY(
            !rbipc_pubsub_publish_slot(ring, slot, idx, ticket, 0, true))) {
        if (RBIPC_UNLIKELY(ring->is_isolated)) {
            rbipc_mpk_deny_write(ring);
        }
        return RBIPC_ERR_BUSY;
    }
    if (RBIPC_UNLIKELY(ring->is_cxl)) {
        /* M-j: also persist the Tier-1 POISONED state field (and the
         * zeroed length on non-packed variants) alongside the seqlock
         * word, so a post-recovery audit sees a consistent poisoned
         * turn. */
        if (!ring->is_packed) {
            rbipc_clwb(rbipc_ring_len_ptr(ring, idx));
        }
        rbipc_clwb(&slot->state);
        rbipc_clwb(rbipc_ring_seq_ptr(ring, idx));
        if (ring->is_soa && !ring->is_trusted) {
            rbipc_clwb(&ring->soa_seqs[idx]);
        }
        rbipc_clwb(&hdr->write_ticket);
        rbipc_clwb_fence();
    }
    if (RBIPC_UNLIKELY(ring->is_isolated)) {
        rbipc_mpk_deny_write(ring);
    }
    atomic_fetch_add_explicit(&hdr->poisoned_slots_count, 1,
                              memory_order_relaxed);
    rbipc_pubsub_signal_waiters(hdr, ring);
    return RBIPC_OK;
}

RBIPC_LEAF
int rbipc_publish(rbipc_ring_t *ring, const void *buf, uint32_t len) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr || !buf)) {
        return RBIPC_ERR_INVAL;
    }
    void *slot_ptr = nullptr;
    uint64_t ticket = 0;
    int rc = rbipc_publish_reserve(ring, len, &slot_ptr, &ticket);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        return rc;
    }
    rbipc_stream_copy_auto(slot_ptr, buf, len);
    return rbipc_publish_commit(ring, ticket, len);
}

RBIPC_LEAF
int rbipc_publish_batch(rbipc_ring_t *ring, uint32_t count,
                        const void *const *bufs, const uint32_t *lens) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr || !bufs || !lens || count == 0)) {
        return RBIPC_ERR_INVAL;
    }
    rbipc_shm_header_t *hdr = ring->hdr;
    /* M-i: a batch spanning more than one full ring revolution would
     * overwrite its own earlier turns (slot_idx(t) == slot_idx(t + cap)),
     * silently corrupting committed messages. Reject up front instead. */
    if (RBIPC_UNLIKELY(count > ring->cached_capacity)) {
        return RBIPC_ERR_INVAL;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (RBIPC_UNLIKELY(
                !bufs[i] || lens[i] > ring->cached_slot_size ||
                (ring->is_packed && lens[i] > RBIPC_PACKED_MAX_LEN))) {
            return RBIPC_ERR_INVAL;
        }
    }

    uint64_t base_ticket = atomic_fetch_add_explicit(
        &hdr->write_ticket, (uint64_t)count, memory_order_relaxed);

    bool all_published = true;
    RBIPC_MPK_WRITE_SCOPE (ring) {
        for (uint32_t i = 0; i < count; ++i) {
            if (!rbipc_pubsub_commit_slot_payload(
                    ring, base_ticket + (uint64_t)i, bufs[i], lens[i])) {
                /* This turn was overwrite-wrapped by a later publisher while
                 * the batch was in flight (BUG-8 CAS guard); keep publishing
                 * the remaining turns and report the loss. */
                all_published = false;
            }
        }
        if (RBIPC_UNLIKELY(ring->is_cxl)) {
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t idx =
                    rbipc_ring_slot_idx(ring, base_ticket + (uint64_t)i);
                /* M-j: flush length (any non-packed variant) and the
                 * Tier-1 state field, not just trusted-SoA lengths. */
                if (!ring->is_packed) {
                    rbipc_clwb(rbipc_ring_len_ptr(ring, idx));
                }
                rbipc_clwb(&RBIPC_SLOTS(ring)[idx].state);
                rbipc_clwb(rbipc_ring_seq_ptr(ring, idx));
                if (ring->is_soa && !ring->is_trusted) {
                    rbipc_clwb(&ring->soa_seqs[idx]);
                }
            }
            rbipc_clwb(&hdr->write_ticket);
            rbipc_clwb_fence();
        }
    }

    rbipc_pubsub_signal_waiters(hdr, ring);

    return all_published ? RBIPC_OK : RBIPC_ERR_BUSY;
}

/* ============================================================================
 * Public Subscriber API Surface
 * ============================================================================
 */

RBIPC_LEAF
int rbipc_sub_create_ex(rbipc_ring_t *ring, bool from_oldest,
                        rbipc_sub_t **out_sub) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr || !out_sub)) {
        return RBIPC_ERR_INVAL;
    }
    rbipc_sub_t *sub = (rbipc_sub_t *)malloc(sizeof(rbipc_sub_t));
    if (RBIPC_UNLIKELY(!sub)) {
        return RBIPC_ERR_NOMEM;
    }
    sub->ring = ring;
    sub->hole_first_seen_ns = 0;

    uint64_t head =
        atomic_load_explicit(&ring->hdr->write_ticket, memory_order_acquire);
    uint32_t cap = ring->cached_capacity;

    if (from_oldest) {
        sub->cursor = (head > cap) ? (head - cap) : 0;
    } else {
        sub->cursor = head;
    }

    *out_sub = sub;
    return RBIPC_OK;
}

RBIPC_LEAF
int rbipc_sub_create(rbipc_ring_t *ring, rbipc_sub_t **out_sub) {
    return rbipc_sub_create_ex(ring, false, out_sub);
}

RBIPC_LEAF
void rbipc_sub_destroy(rbipc_sub_t *sub) {
    if (sub) {
        free(sub);
    }
}

RBIPC_LEAF
int rbipc_sub_poll(rbipc_sub_t *sub, const void **out_buf, uint32_t *out_len,
                   uint64_t *out_seq) {
    if (RBIPC_UNLIKELY(!sub || !sub->ring || !out_buf || !out_len ||
                       !out_seq)) {
        return RBIPC_ERR_INVAL;
    }

    rbipc_ring_t *ring = sub->ring;
    rbipc_shm_header_t *hdr = ring->hdr;
    uint64_t head =
        atomic_load_explicit(&hdr->write_ticket, memory_order_acquire);

    if (sub->cursor >= head) {
        return RBIPC_ERR_EMPTY;
    }

    if (RBIPC_UNLIKELY(
            rbipc_sub_clamp_cursor(sub, head, ring->cached_capacity))) {
        return RBIPC_ERR_OVERFLOW;
    }

    uint32_t idx = rbipc_ring_slot_idx(ring, sub->cursor);
    rbipc_slot_t *slot = &RBIPC_SLOTS(ring)[idx];
    RBIPC_ATOMIC(uint64_t) *seq_ptr = rbipc_ring_seq_ptr(ring, idx);
    uint64_t seq = atomic_load_explicit(seq_ptr, memory_order_acquire);

    if (RBIPC_UNLIKELY(
            !rbipc_slot_is_ready_any(seq, sub->cursor, ring->is_packed))) {
        if (RBIPC_UNLIKELY(sub->cursor < head) &&
            rbipc_pubsub_heal_stalled_turn(ring, sub, slot, idx, seq)) {
            /* Healed (dead publisher): re-evaluate the turn once. */
            seq = atomic_load_explicit(seq_ptr, memory_order_acquire);
        }
        if (!rbipc_slot_is_ready_any(seq, sub->cursor, ring->is_packed)) {
            return RBIPC_ERR_EMPTY;
        }
    }

    {
        uint32_t state = 0;
        uint32_t len = 0;
        rbipc_sub_slot_state_and_len(ring, slot, idx, seq, &state, &len);
        if (RBIPC_UNLIKELY(!ring->is_packed)) {
            /* BUG-9 seqlock re-validation: on non-packed rings state/len live
             * in separate words, so an overwrite-wrap that raced between the
             * sequence load and the state/len loads would deliver a
             * mixed-generation record. Re-load the sequence word and require
             * it to be unchanged (packed rings derive state/len from the
             * sequence word itself and cannot tear). */
            uint64_t seq2 = atomic_load_explicit(seq_ptr, memory_order_acquire);
            if (RBIPC_UNLIKELY(seq2 != seq)) {
                return RBIPC_ERR_EMPTY;
            }
        }
        if (RBIPC_UNLIKELY(state == RBIPC_SLOT_POISONED)) {
            *out_seq = sub->cursor;
            sub->cursor++;
            return RBIPC_ERR_POISONED;
        }
        if (RBIPC_UNLIKELY(len > ring->cached_slot_size)) {
            *out_seq = sub->cursor;
            sub->cursor++;
            return RBIPC_ERR_OVERFLOW;
        }
        if (RBIPC_UNLIKELY(ring->is_isolated)) {
            rbipc_mpk_allow_read(ring);
        }
        *out_buf = rbipc_io_calc_slot_ptr(ring, sub->cursor);
        *out_len = len;
        *out_seq = sub->cursor;
        sub->cursor++;
        return RBIPC_OK;
    }
}

RBIPC_LEAF
int rbipc_sub_poll_batch(rbipc_sub_t *sub, uint32_t max_count,
                         const void **out_bufs, uint32_t *out_lens,
                         uint64_t *out_seqs, uint32_t *out_polled) {
    if (RBIPC_UNLIKELY(!sub || !sub->ring || !out_bufs || !out_lens ||
                       !out_seqs || !out_polled || max_count == 0)) {
        return RBIPC_ERR_INVAL;
    }
    *out_polled = 0;

    rbipc_ring_t *ring = sub->ring;
    rbipc_shm_header_t *hdr = ring->hdr;
    uint64_t head =
        atomic_load_explicit(&hdr->write_ticket, memory_order_acquire);

    if (sub->cursor >= head) {
        return RBIPC_OK;
    }

    if (RBIPC_UNLIKELY(
            rbipc_sub_clamp_cursor(sub, head, ring->cached_capacity))) {
        return RBIPC_ERR_OVERFLOW;
    }

    const rbipc_slot_t *slots = RBIPC_SLOTS(ring);
    uint32_t count = 0;

    while (count < max_count && sub->cursor < head) {
        uint64_t cur = sub->cursor;
        uint32_t idx = rbipc_ring_slot_idx(ring, cur);
        rbipc_slot_t *slot = (rbipc_slot_t *)&slots[idx];
        RBIPC_ATOMIC(uint64_t) *seq_ptr = rbipc_ring_seq_ptr(ring, idx);
        uint64_t seq = atomic_load_explicit(seq_ptr, memory_order_acquire);
        if (!rbipc_slot_is_ready_any(seq, cur, ring->is_packed)) {
            if (RBIPC_UNLIKELY(cur < head) &&
                rbipc_pubsub_heal_stalled_turn(ring, sub, slot, idx, seq)) {
                /* Healed (dead publisher): re-evaluate the turn once. */
                seq = atomic_load_explicit(seq_ptr, memory_order_acquire);
            }
            if (!rbipc_slot_is_ready_any(seq, cur, ring->is_packed)) {
                break;
            }
        }

        uint32_t state = 0;
        uint32_t len = 0;
        rbipc_sub_slot_state_and_len(ring, slot, idx, seq, &state, &len);
        if (RBIPC_UNLIKELY(!ring->is_packed)) {
            /* BUG-9 seqlock re-validation (see rbipc_sub_poll). */
            uint64_t seq2 = atomic_load_explicit(seq_ptr, memory_order_acquire);
            if (RBIPC_UNLIKELY(seq2 != seq)) {
                break;
            }
        }
        if (RBIPC_UNLIKELY(state == RBIPC_SLOT_POISONED)) {
            if (count > 0) {
                break;
            }
            *out_seqs = cur;
            sub->cursor++;
            *out_polled = 0;
            return RBIPC_ERR_POISONED;
        }
        if (RBIPC_UNLIKELY(len > ring->cached_slot_size)) {
            if (count > 0) {
                break;
            }
            *out_seqs = cur;
            sub->cursor++;
            *out_polled = 0;
            return RBIPC_ERR_OVERFLOW;
        }
        if (RBIPC_UNLIKELY(ring->is_isolated && count == 0)) {
            rbipc_mpk_allow_read(ring);
        }

        out_bufs[count] = rbipc_io_calc_slot_ptr(ring, cur);
        out_lens[count] = len;
        out_seqs[count] = cur;
        sub->cursor++;
        count++;
    }

    *out_polled = count;
    return RBIPC_OK;
}

static bool rbipc_pubsub_pred_ready(void *arg) {
    const rbipc_sub_t *sub = (const rbipc_sub_t *)arg;
    const rbipc_shm_header_t *hdr = sub->ring->hdr;
    uint64_t head =
        atomic_load_explicit(&hdr->write_ticket, memory_order_acquire);
    return (sub->cursor < head) || rbipc_ring_is_shutdown(hdr);
}

RBIPC_LEAF
int rbipc_sub_read(rbipc_sub_t *sub, uint64_t timeout_ns, const void **out_buf,
                   uint32_t *out_len, uint64_t *out_seq) {
    if (RBIPC_UNLIKELY(!sub || !sub->ring || !out_buf || !out_len ||
                       !out_seq)) {
        return RBIPC_ERR_INVAL;
    }

    rbipc_ring_t *ring = sub->ring;
    rbipc_shm_header_t *hdr = ring->hdr;
    rbipc_sync_state_t sync_state;
    rbipc_sync_state_init(&sync_state, timeout_ns);

    while (true) {
        int rc = rbipc_sub_poll(sub, out_buf, out_len, out_seq);
        if (rc == RBIPC_OK || rc == RBIPC_ERR_POISONED ||
            rc == RBIPC_ERR_OVERFLOW) {
            return rc;
        }

        if (RBIPC_UNLIKELY(rbipc_ring_is_shutdown(hdr))) {
            return RBIPC_ERR_SHUTDOWN;
        }

        if (RBIPC_UNLIKELY(timeout_ns == 0)) {
            return RBIPC_ERR_EMPTY;
        }

        /* Phase 1: Micro-spin if adaptive wait policy is configured */
        if (ring && (rbipc_ring_wait_policy(ring) & RBIPC_WAIT_ADAPTIVE)) {
            uint32_t spin_budget = rbipc_sync_spin_count();
            for (uint32_t spin = 0; spin < spin_budget; ++spin) {
                rbipc_cpu_pause();
                rc = rbipc_sub_poll(sub, out_buf, out_len, out_seq);
                if (rc == RBIPC_OK || rc == RBIPC_ERR_POISONED ||
                    rc == RBIPC_ERR_OVERFLOW) {
                    return rc;
                }
                if (RBIPC_UNLIKELY(rbipc_ring_is_shutdown(hdr))) {
                    return RBIPC_ERR_SHUTDOWN;
                }
            }
        }

        /* Tier 1: Hardware-assisted monitor-wait (WAITPKG / WFET) */
        if (ring && ((rbipc_ring_wait_policy(ring) & RBIPC_WAIT_ADAPTIVE) ||
                     (rbipc_ring_wait_policy(ring) & RBIPC_WAIT_HW_MONITOR))) {
            if (rbipc_cpu_has_waitpkg() || rbipc_cpu_has_wfxt()) {
                bool is_adapt =
                    (rbipc_ring_wait_policy(ring) & RBIPC_WAIT_ADAPTIVE) != 0U;
                uint32_t substate = is_adapt ? 1U : 0U;
                uint64_t hw_timeout = is_adapt
                                          ? RBIPC_HW_WAIT_ADAPTIVE_TIMEOUT_NS
                                          : RBIPC_HW_WAIT_TIMEOUT_NS;
                int hw_rc = rbipc_sync_hardware_wait_substate(
                    &hdr->write_ticket, hw_timeout, rbipc_pubsub_pred_ready,
                    sub, substate);
                if (hw_rc == RBIPC_OK) {
                    rc = rbipc_sub_poll(sub, out_buf, out_len, out_seq);
                    if (rc == RBIPC_OK || rc == RBIPC_ERR_POISONED ||
                        rc == RBIPC_ERR_OVERFLOW) {
                        return rc;
                    }
                    if (RBIPC_UNLIKELY(rbipc_ring_is_shutdown(hdr))) {
                        return RBIPC_ERR_SHUTDOWN;
                    }
                }
            }
        }

        /* Phase 2: Passive Futex Sleep with Dekker-style double-check */
        rbipc_sync_register_waiter(&hdr->futex_waiters);
        uint32_t expected_fseq =
            atomic_load_explicit(&hdr->futex_seq, memory_order_acquire);
        rc = rbipc_sub_poll(sub, out_buf, out_len, out_seq);
        if (rc == RBIPC_OK || rc == RBIPC_ERR_POISONED ||
            rc == RBIPC_ERR_OVERFLOW) {
            rbipc_sync_deregister_waiter(&hdr->futex_waiters);
            return rc;
        }
        if (RBIPC_UNLIKELY(rbipc_ring_is_shutdown(hdr))) {
            rbipc_sync_deregister_waiter(&hdr->futex_waiters);
            return RBIPC_ERR_SHUTDOWN;
        }

        int wait_rc = rbipc_sync_wait_registered_val_or_shutdown(
            &sync_state, &hdr->futex_seq, expected_fseq, &hdr->futex_waiters,
            &hdr->shutdown_flag);
        if (wait_rc != 0) {
            return wait_rc;
        }
    }
}

RBIPC_LEAF
uint64_t rbipc_sub_get_lag(const rbipc_sub_t *sub) {
    if (RBIPC_UNLIKELY(!sub || !sub->ring || !sub->ring->hdr)) {
        return 0;
    }
    uint64_t head = atomic_load_explicit(&sub->ring->hdr->write_ticket,
                                         memory_order_acquire);
    return (head > sub->cursor) ? (head - sub->cursor) : 0;
}

RBIPC_LEAF
bool rbipc_sub_validate(const rbipc_sub_t *sub, uint64_t seq) {
    if (RBIPC_UNLIKELY(!sub || !sub->ring || !sub->ring->hdr ||
                       !sub->ring->slots)) {
        return false;
    }
    const rbipc_ring_t *ring = sub->ring;
    uint32_t idx = rbipc_ring_slot_idx(ring, seq);
    rbipc_thread_fence(memory_order_acquire);
    uint64_t cur = atomic_load_explicit(rbipc_ring_seq_ptr(ring, idx),
                                        memory_order_acquire);
    return rbipc_slot_is_ready_any(cur, seq, ring->is_packed);
}

RBIPC_LEAF
int rbipc_sub_read_copy(rbipc_sub_t *sub, void *dst, uint32_t max_len,
                        uint32_t *out_len, uint64_t *out_seq) {
    if (RBIPC_UNLIKELY(!sub || !dst || !out_len || !out_seq)) {
        return RBIPC_ERR_INVAL;
    }
    const void *buf = nullptr;
    uint32_t len = 0;
    uint64_t seq = 0;
    int rc = rbipc_sub_poll(sub, &buf, &len, &seq);
    if (rc != RBIPC_OK) {
        return rc;
    }
    if (RBIPC_UNLIKELY(len > max_len)) {
        *out_len = len;
        *out_seq = seq;
        return RBIPC_ERR_OVERFLOW;
    }
    if (len > 0) {
        memcpy(dst, buf, len);
    }
    if (RBIPC_UNLIKELY(!rbipc_sub_validate(sub, seq))) {
        return RBIPC_ERR_OVERFLOW;
    }
    *out_len = len;
    *out_seq = seq;
    return RBIPC_OK;
}
