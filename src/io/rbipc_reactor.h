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
#include "rbipc_cxl.h"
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
 * @brief Evaluate whether a descriptor refers to a kernel eventfd object.
 * @details Zero-trust type check via the readlink(2) target of
 *          /proc/self/fd/N (anon_inode:[eventfd]); used before binding a
 *          caller- or peer-supplied descriptor as a ring's eventfd so the
 *          reactor's 8-byte signal writes can never land in an arbitrary
 *          object (e.g. a memfd holding shared memory).
 *
 * @param[in] fd Descriptor to classify.
 * @return true if the descriptor resolves to an eventfd anon_inode.
 */
RBIPC_NODISCARD RBIPC_INTERNAL bool rbipc_fd_is_eventfd(int fd);

/**
 * @brief Dispatch an edge-coalesced readiness signal via the bound eventfd if
 *        reactor waiters are present and the dedicated ABI v3 NAPI latch
 *        (@c hdr->eventfd_signaled) is unarmed.
 *
 * @param[in] ring Ring buffer handle.
 */
RBIPC_INLINE void rbipc_reactor_signal(const rbipc_ring_t *ring) {
    int bound =
        RBIPC_UNLIKELY(ring && ring->hdr)
            ? atomic_load_explicit(&ring->event_fd, memory_order_relaxed)
            : -1;
    if (RBIPC_UNLIKELY(ring && bound >= 0)) {
        /* Dekker Store-Load fence between slot->sequence publication and
         * checking the NAPI coalescing latch so a concurrent drain() cannot
         * miss an edge wakeup. */
        rbipc_thread_fence(memory_order_seq_cst);
        if (atomic_load_explicit(&ring->hdr->eventfd_waiters,
                                 memory_order_relaxed) > 0U &&
            atomic_load_explicit(&ring->hdr->eventfd_signaled,
                                 memory_order_relaxed) == 0U) {
            if (atomic_exchange_explicit(&ring->hdr->eventfd_signaled, 1U,
                                         memory_order_acq_rel) == 0U) {
                if (RBIPC_UNLIKELY(ring->is_cxl)) {
                    rbipc_clwb(&ring->hdr->eventfd_signaled);
                    rbipc_clwb_fence();
                }
                uint64_t val = 1;
                ssize_t ret = write(bound, &val, sizeof(val));
                (void)ret;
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
