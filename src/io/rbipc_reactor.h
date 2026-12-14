/**
 * @file rbipc_reactor.h
 * @brief Asynchronous eventfd and epoll reactor notification engine.
 *
 * @details Implements non-blocking eventfd descriptor allocation, binding,
 * notification dispatching, and counter draining for integration into event
 * loop reactors (epoll, io_uring).
 *
 * References:
 * - eventfd(2) / epoll(7) asynchronous edge/level triggered readiness
 * multiplexing.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_REACTOR_H
#define RBIPC_REACTOR_H

#include "rbipc.h"
#include "rbipc_attr.h"
#include "rbipc_internal.h"

#include <unistd.h>

/**
 * @brief Enable asynchronous eventfd signaling on the ring buffer instance.
 *
 * @param[in,out] ring   Ring buffer handle.
 * @param[out]    out_fd Location to store the created eventfd descriptor.
 *
 * @return RBIPC_OK on success, RBIPC_ERR_INVAL if parameters invalid,
 * RBIPC_ERR_SYS on syscall failure.
 */
RBIPC_NODISCARD RBIPC_INTERNAL RBIPC_LEAF int rbipc_reactor_enable(
    rbipc_ring_t *RBIPC_RESTRICT ring, int *RBIPC_RESTRICT out_fd);

/**
 * @brief Bind an external eventfd file descriptor to the ring buffer instance.
 *
 * @param[in,out] ring     Ring buffer handle.
 * @param[in]     event_fd Pre-created eventfd descriptor to bind.
 *
 * @return RBIPC_OK on success, or RBIPC_ERR_INVAL if arguments invalid.
 */
RBIPC_NODISCARD RBIPC_INTERNAL RBIPC_LEAF int rbipc_reactor_set_fd(
    rbipc_ring_t *RBIPC_RESTRICT ring, int event_fd);

/**
 * @brief Query currently bound eventfd file descriptor from ring buffer
 * instance.
 *
 * @param[in]  ring   Ring buffer handle.
 * @param[out] out_fd Location to store the bound descriptor.
 *
 * @return RBIPC_OK on success, RBIPC_ERR_NOTSUP if no eventfd is enabled.
 */
RBIPC_NODISCARD RBIPC_INTERNAL RBIPC_LEAF int rbipc_reactor_get_fd(
    const rbipc_ring_t *RBIPC_RESTRICT ring, int *RBIPC_RESTRICT out_fd);

/**
 * @brief Drain accumulated eventfd counter to reset readiness state.
 *
 * @param[in] ring Ring buffer handle.
 *
 * @return RBIPC_OK on success, RBIPC_ERR_NOTSUP if disabled, RBIPC_ERR_SYS on
 * failure.
 */
RBIPC_INTERNAL RBIPC_LEAF int rbipc_reactor_drain(
    const rbipc_ring_t *RBIPC_RESTRICT ring);

/**
 * @brief High bit of @c hdr->eventfd_waiters used as a NAPI-style IRQ
 *        coalescing latch.
 *
 * @details Inspired by Linux NAPI / @c iwl_pcie interrupt amortization: once a
 *          producer or consumer flips this bit from 0 -> 1 and issues a single
 *          @c write(event_fd, &1, 8), subsequent commits/releases observe the
 *          latched bit via a relaxed load and skip redundant kernel syscalls
 *          until the reactor calls @ref rbipc_reactor_drain() to re-arm it.
 *          Preserves ABI v2 header geometry (zero extra header bytes).
 */
#define RBIPC_EVENTFD_SIGNALED_BIT (1U << 30U)
#define RBIPC_EVENTFD_COUNT_MASK (RBIPC_EVENTFD_SIGNALED_BIT - 1U)

/**
 * @brief Dispatch an edge-coalesced readiness signal via the bound eventfd if
 *        reactor waiters are present and the NAPI latch is unarmed.
 *
 * @param[in] ring Ring buffer handle.
 */
RBIPC_INLINE void rbipc_reactor_signal(const rbipc_ring_t *ring) {
    if (RBIPC_UNLIKELY(ring && ring->event_fd >= 0 && ring->hdr)) {
        /* Dekker Store-Load fence between slot->sequence publication and
         * checking the NAPI coalescing latch so a concurrent drain() cannot
         * miss an edge wakeup. */
        atomic_thread_fence(memory_order_seq_cst);
        uint32_t state = (uint32_t)atomic_load_explicit(
            &ring->hdr->eventfd_waiters, memory_order_relaxed);
        while ((state & RBIPC_EVENTFD_COUNT_MASK) > 0U &&
               (state & RBIPC_EVENTFD_SIGNALED_BIT) == 0U) {
            uint32_t next = state | RBIPC_EVENTFD_SIGNALED_BIT;
            if (atomic_compare_exchange_weak_explicit(
                    &ring->hdr->eventfd_waiters, &state, next,
                    memory_order_acq_rel, memory_order_relaxed)) {
                uint64_t val = 1;
                ssize_t ret = write(ring->event_fd, &val, sizeof(val));
                (void)ret;
                break;
            }
        }
    }
}

/**
 * @brief Tear down and clean up reactor descriptors associated with a ring
 * handle on detach.
 *
 * @param[in,out] ring Ring buffer handle being detached.
 */
RBIPC_INTERNAL RBIPC_LEAF void rbipc_reactor_cleanup(rbipc_ring_t *ring);

#endif /* RBIPC_REACTOR_H */
