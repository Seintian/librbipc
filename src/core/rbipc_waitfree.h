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
    payload_offset; /**< Byte offset in data ring for payload */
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

#ifdef __cplusplus
}
#endif

#endif /* RBIPC_WAITFREE_H */
