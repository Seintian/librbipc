/**
 * @file rbipc_uintr.h
 * @brief User-space inter-processor hardware interrupt (UINTR / SENDUIPI)
 * interfaces and ABI v3 SHM waiter-mask coordination.
 *
 * @details Implements hardware+kernel capability probing, Linux UINTR UITT
 * sender/receiver lifecycle wrappers, ABI v3 shared-memory waiter-mask bit
 * management (Cache Line 11: @c uintr_waiter_mask and @c uintr_peer_count),
 * and direct Ring 3 @c SENDUIPI delivery when supported by both CPU and kernel.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_UINTR_H
#define RBIPC_UINTR_H

#include "rbipc.h"
#include "rbipc_attr.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Maximum number of UINTR peer waiter slots tracked in the 64-bit SHM
 * waiter mask. */
#define RBIPC_UINTR_MAX_PEERS 64U

/**
 * @brief Registers the calling thread as a UINTR receiver and creates a
 *        user-interrupt vector file descriptor (@c uvec_fd).
 *
 * @param[in] vector  User-interrupt vector number in [0, 63].
 * @param[in] handler Interrupt handler entry point (must be non-NULL).
 * @return Non-negative @c uvec_fd on success, @c RBIPC_ERR_NOTSUP if CPU or
 *         kernel lacks UINTR support, @c RBIPC_ERR_INVAL on invalid arguments,
 *         or @c RBIPC_ERR_SYS on kernel failure.
 */
RBIPC_INTERNAL int rbipc_uintr_register_receiver(uint64_t vector,
                                                 void (*handler)(void *,
                                                                 uint64_t));

/**
 * @brief Unregisters the calling thread's UINTR receiver handler and closes
 *        its @c uvec_fd if non-negative.
 *
 * @param[in] uvec_fd File descriptor returned by
 *                    rbipc_uintr_register_receiver() (or -1 if already closed).
 * @return @c RBIPC_OK on success, @c RBIPC_ERR_NOTSUP if UINTR is unsupported,
 *         or @c RBIPC_ERR_SYS on kernel failure.
 */
RBIPC_INTERNAL int rbipc_uintr_unregister_receiver(int uvec_fd);

/**
 * @brief Registers the calling thread as a UINTR sender targeting @p uvec_fd.
 *
 * @param[in] uvec_fd Receiver's user-interrupt vector FD (e.g. received via
 *                    SCM_RIGHTS).
 * @return Non-negative UITT index (@c uipi_index) on success,
 *         @c RBIPC_ERR_NOTSUP if UINTR is unsupported, @c RBIPC_ERR_INVAL if
 *         @p uvec_fd < 0, or @c RBIPC_ERR_SYS on kernel failure.
 */
RBIPC_INTERNAL int rbipc_uintr_register_sender(int uvec_fd);

/**
 * @brief Unregisters a previously registered UINTR sender UITT entry.
 *
 * @param[in] uipi_index Non-negative UITT index from
 *                       rbipc_uintr_register_sender().
 * @return @c RBIPC_OK on success, @c RBIPC_ERR_NOTSUP if UINTR is unsupported,
 *         @c RBIPC_ERR_INVAL if @p uipi_index < 0, or @c RBIPC_ERR_SYS on
 *         kernel failure.
 */
RBIPC_INTERNAL int rbipc_uintr_unregister_sender(int uipi_index);

/**
 * @brief Arms a peer's waiter bit in the ABI v3 SHM header (@c
 * uintr_waiter_mask) and increments @c uintr_peer_count if newly armed.
 *
 * @param[in,out] hdr       Shared memory header (must be non-NULL).
 * @param[in]     peer_slot Peer bit index in [0, 63].
 * @return @c true if the bit transitioned from 0 to 1, @c false otherwise.
 */
RBIPC_INTERNAL bool rbipc_uintr_set_waiter_bit(rbipc_shm_header_t *hdr,
                                               uint32_t peer_slot);

/**
 * @brief Clears a peer's waiter bit in the ABI v3 SHM header (@c
 * uintr_waiter_mask) and decrements @c uintr_peer_count if previously armed.
 *
 * @param[in,out] hdr       Shared memory header (must be non-NULL).
 * @param[in]     peer_slot Peer bit index in [0, 63].
 * @return @c true if the bit transitioned from 1 to 0, @c false otherwise.
 */
RBIPC_INTERNAL bool rbipc_uintr_clear_waiter_bit(rbipc_shm_header_t *hdr,
                                                 uint32_t peer_slot);

/**
 * @brief Reads the current 64-bit UINTR waiter bitmask from the ABI v3 header.
 *
 * @param[in] hdr Shared memory header.
 * @return Current @c uintr_waiter_mask (0 if @p hdr is NULL).
 */
RBIPC_INTERNAL uint64_t
rbipc_uintr_get_waiter_mask(const rbipc_shm_header_t *hdr);

/**
 * @brief Enables user-interrupt delivery (sets @c UIF = 1 via @c STUI) on the
 *        calling thread.
 * @return @c true if @c STUI executed, @c false if UINTR is unavailable.
 */
RBIPC_INTERNAL bool rbipc_uintr_stui(void);

/**
 * @brief Masks user-interrupt delivery (clears @c UIF = 0 via @c CLUI) on the
 *        calling thread.
 * @return @c true if @c CLUI executed, @c false if UINTR is unavailable.
 */
RBIPC_INTERNAL bool rbipc_uintr_clui(void);

/**
 * @brief Queries the current User Interrupt Flag (@c UIF) via @c TESTUI.
 * @return @c true if UINTR is available and @c UIF == 1, @c false otherwise.
 */
RBIPC_INTERNAL bool rbipc_uintr_testui(void);

/**
 * @brief Blocks the calling receiver thread in kernel @c uintr_wait(2) until a
 *        user interrupt arrives or a signal interrupts the call.
 *
 * @param[in] flags Syscall flags (must be 0 in current Linux UINTR RFC).
 * @return @c RBIPC_OK on wakeup, @c RBIPC_ERR_NOTSUP if UINTR is unavailable,
 *         or @c RBIPC_ERR_SYS on kernel error.
 */
RBIPC_INTERNAL int rbipc_uintr_wait(uint64_t flags);

/**
 * @brief Sends a direct hardware core-to-core interrupt signal to the target
 * peer via @c SENDUIPI.
 *
 * @param[in] target_vector Registered 0-based UITT sender index (@c uipi_index
 *                          in [0, 63]).
 * @return @c true if interrupt was delivered in hardware, @c false if UINTR is
 *         unavailable or @p target_vector is out of range.
 */
RBIPC_INTERNAL bool rbipc_uintr_signal_peer(uint64_t target_vector);

#ifdef __cplusplus
}
#endif

#endif /* RBIPC_UINTR_H */
