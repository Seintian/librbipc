/**
 * @file rbipc_waitfree.h
 * @brief Bounded Wait-Free Concurrent Queue (wCQ) helping mechanics.
 *
 * @details Implements Nikolaev & Ravindran's bounded wait-free helping
 * algorithm (SPAA 2022). Provides dual-path execution: an ultra-fast lock-free
 * ticket path and a bounded cooperative helping slow path with deterministic
 * O(P) step complexity, eliminating thread starvation and tail latency spikes
 * under OS preemption.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_WAITFREE_H
#define RBIPC_WAITFREE_H

#include "rbipc.h"
#include "rbipc_attr.h"
#include "rbipc_cstd.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RBIPC_HELP_MAX_PEERS 64U

/**
 * @def RBIPC_HELP_WAIT_ROUNDS_MULT
 * @brief Multiplier applied to RBIPC_HELP_MAX_PEERS to bound cooperative wait
 * rounds.
 */
#define RBIPC_HELP_WAIT_ROUNDS_MULT 4U

enum rbipc_help_state RBIPC_ENUM_TYPE(uint32_t) {
    RBIPC_HELP_IDLE = 0,
    RBIPC_HELP_POSTED = 1,
    RBIPC_HELP_IN_PROGRESS = 2,
    RBIPC_HELP_COMPLETED = 3,
    RBIPC_HELP_FAILED = 4,
    RBIPC_HELP_PREPARING = 5,
};

enum rbipc_help_op RBIPC_ENUM_TYPE(uint32_t) {
    RBIPC_HELP_OP_WRITE = 1,
    RBIPC_HELP_OP_READ = 2,
    /**
     * v3.1 production wire-up: a READ_RELEASE request is posted by a consumer
     * AFTER its payload copy is complete; the helper performs the release
     * (slot vacating + bookkeeping + producer wakeup) on the poster's behalf.
     * Distinct from @ref RBIPC_HELP_OP_READ, whose passive contract ("notify
     * the poster when the turn is ready to read") is unchanged.
     */
    RBIPC_HELP_OP_READ_RELEASE = 3,
};

/**
 * @struct rbipc_help_slot
 * @brief Cache-aligned cooperative helper slot descriptor in shared memory.
 */
typedef struct rbipc_help_slot {
    alignas(RBIPC_CACHE_LINE)
        RBIPC_ATOMIC(uint64_t) ticket;  /**< Target ring slot ticket */
    RBIPC_ATOMIC(uint32_t) state;       /**< enum rbipc_help_state */
    RBIPC_ATOMIC(uint32_t) op;          /**< enum rbipc_help_op */
    RBIPC_ATOMIC(uint32_t) payload_len; /**< Length of payload */
    RBIPC_ATOMIC(uint32_t) owner_pid;   /**< PID of requesting peer */
    RBIPC_ATOMIC(uint32_t)
    helper_pid; /**< PID of peer that rendered assistance */
    RBIPC_ATOMIC(uint32_t) reserved0;
    RBIPC_ATOMIC(uint64_t)
    gen; /**< Request generation token (ABA guard): bumped by every claim in
            rbipc_waitfree_publish_request(); helpers validate it around the
            descriptor loads so a request reclaimed by the stale-slot
            normalization can never be executed against a newer request's
            torn descriptor. Was payload_offset, retired with the v3.1
            unified staging contract. */
#if RBIPC_CACHE_LINE > 40U
    uint8_t inline_staging[RBIPC_CACHE_LINE - 40U]; /**< Dynamic payload staging
                                                       up to cache line size */
#else
    uint8_t inline_staging[8];
#endif
} rbipc_help_slot_t;

static_assert(sizeof(rbipc_help_slot_t) == RBIPC_CACHE_LINE,
              "rbipc_help_slot_t size must match RBIPC_CACHE_LINE");
static_assert(alignof(rbipc_help_slot_t) == RBIPC_CACHE_LINE,
              "rbipc_help_slot_t must be aligned to RBIPC_CACHE_LINE boundary");

/**
 * @brief Initialize all helper slots in the cooperative helping table.
 *
 * @param[out] table Array of @ref RBIPC_HELP_MAX_PEERS helper slots.
 * @param[in]  count Number of slots to initialize (up to @ref
 * RBIPC_HELP_MAX_PEERS).
 */
RBIPC_INTERNAL void rbipc_waitfree_init_table(rbipc_help_slot_t *table,
                                              uint32_t count);

/**
 * @brief Registers the current process/thread in the cooperative helper array.
 *
 * @param[in,out] ring Ring buffer handle.
 * @return @ref RBIPC_OK on success, @ref RBIPC_ERR_FULL if helper array is
 * saturated.
 */
RBIPC_NODISCARD RBIPC_INTERNAL int rbipc_waitfree_register_peer(
    rbipc_ring_t *ring);

/**
 * @brief Unregisters the current process/thread from the cooperative helper
 * array.
 *
 * @param[in,out] ring Ring buffer handle.
 */
RBIPC_INTERNAL void rbipc_waitfree_unregister_peer(rbipc_ring_t *ring);

/**
 * @brief Actively scans cooperative helper slots to assist stalled concurrent
 * peers.
 *
 * @param[in] ring Ring buffer handle.
 */
RBIPC_INTERNAL void rbipc_waitfree_cooperative_help(rbipc_ring_t *ring);

/**
 * @brief Publishes an operation to the cooperative slow path and awaits bounded
 * completion.
 *
 * @param[in] ring       Ring buffer handle.
 * @param[in] ticket     Claimed ticket.
 * @param[in] op         Operation type (WRITE or READ).
 * @param[in] buf        Payload buffer.
 * @param[in] len        Payload length in bytes.
 * @param[in] timeout_ns Maximum timeout in nanoseconds (or UINT64_MAX).
 * @return @ref RBIPC_OK on success, error code on timeout/failure.
 */
RBIPC_NODISCARD RBIPC_INTERNAL int rbipc_waitfree_post_and_wait(
    rbipc_ring_t *ring, uint64_t ticket, uint32_t op, const void *buf,
    size_t len, uint64_t timeout_ns);

/**
 * @brief Neutralize pending WRITE help requests for a ticket before an abort
 * mutates the slot (M-d). See rbipc_waitfree.c for the full protocol.
 *
 * @return RBIPC_OK when no helper can commit @p ticket anymore;
 *         RBIPC_ERR_BUSY when a helper is still IN_PROGRESS (caller must not
 *         touch the slot).
 */
RBIPC_NODISCARD RBIPC_INTERNAL int rbipc_waitfree_cancel_write_help(
    rbipc_ring_t *ring, uint64_t ticket);

/**
 * @brief Production WAIT_FREE write commit (v3.1 wCQ wire-up, ROADMAP 20.6).
 *
 * @details Stages the payload into the ring slot buffer, announces the pending
 * WRITE turn in the cooperative help table (descriptor: ticket + length; the
 * payload itself is already staged), attempts the commit on the posting
 * producer, and retires the announcement. A peer thread executing
 * rbipc_waitfree_cooperative_help() (armed at every blocking slow path) claims
 * the announcement and completes the commit if the producer is preempted
 * between the reservation and the commit. Commit arbitration between poster
 * and helper goes through the slot state/sequence CAS: a helper that wins the
 * race is reported as success, a poisoner that wins is reported as
 * RBIPC_ERR_BUSY (the caller re-reserves, matching the non-helped path).
 *
 * @param[in] ring  Ring handle with RBIPC_FLAG_WAIT_FREE.
 * @param[in] ticket Reservation ticket returned by rbipc_reserve_write*.
 * @param[in] buf   Payload to stage (may be nullptr when @p len is 0).
 * @param[in] len   Payload length in bytes.
 * @return RBIPC_OK on commit, RBIPC_ERR_BUSY when the turn was poisoned
 *         (caller retries), or an error code.
 */
RBIPC_NODISCARD RBIPC_INTERNAL int rbipc_waitfree_write_commit_help(
    rbipc_ring_t *ring, uint64_t ticket, const void *buf, uint32_t len);

/**
 * @brief Production WAIT_FREE read release (v3.1 wCQ wire-up, ROADMAP 20.6).
 *
 * @details Announces the pending release of the read turn @p ticket in the
 * cooperative help table and attempts the release on the posting consumer; a
 * peer thread rendering cooperative assistance performs the release if the
 * consumer is preempted between its payload copy and the release. The caller
 * MUST have completed its payload copy before calling (a POSTED release
 * request implies the data has been consumed). Cross-process lease
 * arbitration on leased rings cannot be rendered by a helper from another
 * process (the lease CAS expects the poster's pid); in that case the request
 * reverts to POSTED and the poster completes it when scheduled.
 *
 * @param[in] ring   Ring handle with RBIPC_FLAG_WAIT_FREE.
 * @param[in] ticket Read-turn ticket returned by the read acquisition.
 * @return RBIPC_OK on release, or an error code.
 */
RBIPC_NODISCARD RBIPC_INTERNAL int rbipc_waitfree_read_release_help(
    rbipc_ring_t *ring, uint64_t ticket);

/**
 * @brief Test/protocol primitive: stage and announce a WRITE turn without
 * attempting the commit (the poster "stalls" after posting).
 *
 * @return The claimed help slot, or nullptr when the help table is saturated.
 */
RBIPC_INTERNAL rbipc_help_slot_t *rbipc_waitfree_write_post(rbipc_ring_t *ring,
                                                            uint64_t ticket,
                                                            const void *buf,
                                                            uint32_t len);

/**
 * @brief Test/protocol primitive: retire a posted request (poster-side
 * cleanup + hdr->active_help_requests decrement).
 */
RBIPC_INTERNAL void rbipc_waitfree_retire_request(rbipc_ring_t *ring,
                                                  rbipc_help_slot_t *help);

/**
 * @brief Test/protocol primitive: announce a READ_RELEASE turn without
 * attempting the release (the caller "stalls" after posting; the payload
 * must already be copied out).
 *
 * @return The claimed help slot, or nullptr when the help table is saturated.
 */
RBIPC_INTERNAL rbipc_help_slot_t *rbipc_waitfree_read_post(rbipc_ring_t *ring,
                                                           uint64_t ticket);

#ifdef __cplusplus
}
#endif

#endif /* RBIPC_WAITFREE_H */
