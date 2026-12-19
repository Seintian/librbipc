/**
 * @file rbipc_uintr.c
 * @brief Implementation of Linux Intel User Interrupts (UINTR / SENDUIPI)
 * probing, UITT lifecycle wrappers, and ABI v3 SHM waiter-mask coordination.
 *
 * @details Verifies both hardware capability (CPUID Leaf 7, Subleaf 0, EDX[5])
 * and live Linux kernel UINTR syscall support (@c __NR_uintr_register_handler
 * .. @c __NR_uintr_wait) before ever permitting Ring 3 @c SENDUIPI execution,
 * preventing \#UD / \#GP(0) faults on hosts lacking kernel UINTR enablement.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc.h"
#include "rbipc_cstd.h"
#include "rbipc_math.h"
#include "rbipc_uintr.h"

#include <errno.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <unistd.h>

#if defined(__x86_64__) || defined(_M_X64)
#include <cpuid.h>

#define RBIPC_CPUID_EDX_UINTR_BIT (1U << 5U)

/* Linux x86-64 UINTR syscall numbers (Intel Linux UINTR RFC v10+). */
#ifdef __NR_uintr_register_handler
#define RBIPC_SYS_UINTR_REGISTER_HANDLER __NR_uintr_register_handler
#else
#define RBIPC_SYS_UINTR_REGISTER_HANDLER 471
#endif
#ifdef __NR_uintr_unregister_handler
#define RBIPC_SYS_UINTR_UNREGISTER_HANDLER __NR_uintr_unregister_handler
#else
#define RBIPC_SYS_UINTR_UNREGISTER_HANDLER 472
#endif
#ifdef __NR_uintr_create_fd
#define RBIPC_SYS_UINTR_CREATE_FD __NR_uintr_create_fd
#else
#define RBIPC_SYS_UINTR_CREATE_FD 473
#endif
#ifdef __NR_uintr_register_sender
#define RBIPC_SYS_UINTR_REGISTER_SENDER __NR_uintr_register_sender
#else
#define RBIPC_SYS_UINTR_REGISTER_SENDER 474
#endif
#ifdef __NR_uintr_unregister_sender
#define RBIPC_SYS_UINTR_UNREGISTER_SENDER __NR_uintr_unregister_sender
#else
#define RBIPC_SYS_UINTR_UNREGISTER_SENDER 475
#endif
#ifdef __NR_uintr_wait
#define RBIPC_SYS_UINTR_WAIT __NR_uintr_wait
#else
#define RBIPC_SYS_UINTR_WAIT 476
#endif

/** @brief Cached process-wide UINTR probe state (-1 unprobed, 0 no, 1 yes). */
static RBIPC_ATOMIC(int) g_uintr_probe_state = -1;

static bool rbipc_uintr_probe_hw_and_kernel(void) {
    unsigned int max_leaf = __get_cpuid_max(0, nullptr);
    if (max_leaf < 7U) {
        return false;
    }

    unsigned int eax = 0;
    unsigned int ebx = 0;
    unsigned int ecx = 0;
    unsigned int edx = 0;
    __cpuid_count(7, 0, eax, ebx, ecx, edx);
    if ((edx & RBIPC_CPUID_EDX_UINTR_BIT) == 0U) {
        return false;
    }

    /* Probe kernel CR4.UINTR & syscall support without mutating state:
     * unregister_handler(0) returns -1 with EINVAL on UINTR kernels when no
     * handler is registered, or -1 with ENOSYS on non-UINTR kernels. */
    errno = 0;
    long rc = syscall(RBIPC_SYS_UINTR_UNREGISTER_HANDLER, 0UL);
    if (rc == 0) {
        return true;
    }
    /* Treat seccomp EPERM as unsupported as well (same policy as the futex
     * waitv probe): a seccomp-filtered container denies unknown syscalls with
     * EPERM, which must not be reported as UINTR capability. Genuine UINTR
     * kernels answer unregister_handler(0) with EINVAL when no handler is
     * registered, so they are still detected. */
    return (errno != ENOSYS && errno != EPERM);
}
#endif /* defined(__x86_64__) || defined(_M_X64) */

bool rbipc_uintr_available(void) {
#if defined(__x86_64__) || defined(_M_X64)
    int state =
        atomic_load_explicit(&g_uintr_probe_state, memory_order_acquire);
    if (state >= 0) {
        return state != 0;
    }
    bool supported = rbipc_uintr_probe_hw_and_kernel();
    atomic_store_explicit(&g_uintr_probe_state, supported ? 1 : 0,
                          memory_order_release);
    return supported;
#else
    return false;
#endif
}

int rbipc_uintr_register_receiver(uint64_t vector,
                                  void (*handler)(void *, uint64_t)) {
    if (!rbipc_uintr_available()) {
        return RBIPC_ERR_NOTSUP;
    }
    if (!handler || vector >= RBIPC_UINTR_MAX_PEERS) {
        return RBIPC_ERR_INVAL;
    }
#if defined(__x86_64__) || defined(_M_X64)
    if (syscall(RBIPC_SYS_UINTR_REGISTER_HANDLER, handler, 0UL) != 0) {
        return (errno == ENOSYS) ? RBIPC_ERR_NOTSUP : RBIPC_ERR_SYS;
    }
    long fd = syscall(RBIPC_SYS_UINTR_CREATE_FD, vector, 0UL);
    if (fd < 0) {
        (void)syscall(RBIPC_SYS_UINTR_UNREGISTER_HANDLER, 0UL);
        return (errno == ENOSYS) ? RBIPC_ERR_NOTSUP : RBIPC_ERR_SYS;
    }
    return (int)fd;
#else
    return RBIPC_ERR_NOTSUP;
#endif
}

int rbipc_uintr_unregister_receiver(int uvec_fd) {
    if (uvec_fd >= 0) {
        (void)close(uvec_fd);
    }
    if (!rbipc_uintr_available()) {
        return RBIPC_ERR_NOTSUP;
    }
#if defined(__x86_64__) || defined(_M_X64)
    if (syscall(RBIPC_SYS_UINTR_UNREGISTER_HANDLER, 0UL) != 0) {
        if (errno == ENOSYS) {
            return RBIPC_ERR_NOTSUP;
        }
        return RBIPC_ERR_SYS;
    }
    return RBIPC_OK;
#else
    return RBIPC_ERR_NOTSUP;
#endif
}

int rbipc_uintr_register_sender(int uvec_fd) {
    if (!rbipc_uintr_available()) {
        return RBIPC_ERR_NOTSUP;
    }
    if (uvec_fd < 0) {
        return RBIPC_ERR_INVAL;
    }
#if defined(__x86_64__) || defined(_M_X64)
    long idx = syscall(RBIPC_SYS_UINTR_REGISTER_SENDER, uvec_fd, 0UL);
    if (idx < 0) {
        return (errno == ENOSYS) ? RBIPC_ERR_NOTSUP : RBIPC_ERR_SYS;
    }
    return (int)idx;
#else
    return RBIPC_ERR_NOTSUP;
#endif
}

int rbipc_uintr_unregister_sender(int uipi_index) {
    if (!rbipc_uintr_available()) {
        return RBIPC_ERR_NOTSUP;
    }
    if (uipi_index < 0) {
        return RBIPC_ERR_INVAL;
    }
#if defined(__x86_64__) || defined(_M_X64)
    if (syscall(RBIPC_SYS_UINTR_UNREGISTER_SENDER, (unsigned int)uipi_index,
                0UL) != 0) {
        return (errno == ENOSYS) ? RBIPC_ERR_NOTSUP : RBIPC_ERR_SYS;
    }
    return RBIPC_OK;
#else
    return RBIPC_ERR_NOTSUP;
#endif
}

bool rbipc_uintr_set_waiter_bit(rbipc_shm_header_t *hdr, uint32_t peer_slot) {
    if (!hdr || peer_slot >= RBIPC_UINTR_MAX_PEERS) {
        return false;
    }
    uint64_t bit = 1ULL << peer_slot;
    uint64_t prev = atomic_fetch_or_explicit(&hdr->uintr_waiter_mask, bit,
                                             memory_order_acq_rel);
    if ((prev & bit) != 0ULL) {
        return false;
    }
    /* Delta update (not a popcount store): only the thread whose fetch_or
     * transitioned the bit 0->1 increments, so concurrent arming/clearing of
     * overlapping bits can never publish a stale popcount derived from a lost
     * mask update. Together with the symmetric decrement in
     * rbipc_uintr_clear_waiter_bit() this maintains the invariant
     * uintr_peer_count == popcount(uintr_waiter_mask): both fields are
     * zero-initialized at ring creation (rbipc_ring_init_header_defaults) and
     * every mask transition goes through these two functions. */
    atomic_fetch_add_explicit(&hdr->uintr_peer_count, 1U, memory_order_relaxed);
    return true;
}

bool rbipc_uintr_clear_waiter_bit(rbipc_shm_header_t *hdr, uint32_t peer_slot) {
    if (!hdr || peer_slot >= RBIPC_UINTR_MAX_PEERS) {
        return false;
    }
    uint64_t bit = 1ULL << peer_slot;
    uint64_t prev = atomic_fetch_and_explicit(&hdr->uintr_waiter_mask, ~bit,
                                              memory_order_acq_rel);
    if ((prev & bit) == 0ULL) {
        return false;
    }
    /* Symmetric delta decrement: exactly one decrement per 1->0 mask
     * transition keeps count == popcount(uintr_waiter_mask) under concurrent
     * set/clear. The non-zero guard only fires on externally corrupted SHM
     * (a set bit with an already-zero count): skipping the decrement keeps
     * the counter non-negative and equal to the remaining popcount instead of
     * wrapping to UINT32_MAX; under the invariant it is unreachable because
     * count == popcount(mask) >= 1 whenever a bit is set. */
    uint32_t prev_count =
        atomic_load_explicit(&hdr->uintr_peer_count, memory_order_relaxed);
    if (prev_count != 0U) {
        atomic_fetch_sub_explicit(&hdr->uintr_peer_count, 1U,
                                  memory_order_relaxed);
    }
    return true;
}

uint64_t rbipc_uintr_get_waiter_mask(const rbipc_shm_header_t *hdr) {
    if (!hdr) {
        return 0ULL;
    }
    return atomic_load_explicit(&hdr->uintr_waiter_mask, memory_order_acquire);
}

bool rbipc_uintr_stui(void) {
    if (!rbipc_uintr_available()) {
        return false;
    }
#if defined(__x86_64__) || defined(_M_X64)
    /* Raw encoding for `stui` (F3 0F 01 EF). */
    __asm__ __volatile__(".byte 0xf3, 0x0f, 0x01, 0xef" ::: "memory");
    return true;
#else
    return false;
#endif
}

bool rbipc_uintr_clui(void) {
    if (!rbipc_uintr_available()) {
        return false;
    }
#if defined(__x86_64__) || defined(_M_X64)
    /* Raw encoding for `clui` (F3 0F 01 EE). */
    __asm__ __volatile__(".byte 0xf3, 0x0f, 0x01, 0xee" ::: "memory");
    return true;
#else
    return false;
#endif
}

bool rbipc_uintr_testui(void) {
    if (!rbipc_uintr_available()) {
        return false;
    }
#if defined(__x86_64__) || defined(_M_X64)
    /* Raw encoding for `testui` (F3 0F 01 ED): copies UIF into CF. */
    unsigned char cf = 0;
    __asm__ __volatile__(".byte 0xf3, 0x0f, 0x01, 0xed\n\t"
                         "setc %0"
                         : "=r"(cf)
                         :
                         : "cc");
    return cf != 0U;
#else
    return false;
#endif
}

int rbipc_uintr_wait(uint64_t flags) {
    if (!rbipc_uintr_available()) {
        return RBIPC_ERR_NOTSUP;
    }
#if defined(__x86_64__) || defined(_M_X64)
    if (syscall(RBIPC_SYS_UINTR_WAIT, (unsigned long)flags) != 0) {
        if (errno == ENOSYS) {
            return RBIPC_ERR_NOTSUP;
        }
        return (errno == EINTR) ? RBIPC_OK : RBIPC_ERR_SYS;
    }
    return RBIPC_OK;
#else
    (void)flags;
    return RBIPC_ERR_NOTSUP;
#endif
}

bool rbipc_uintr_signal_peer(uint64_t target_vector) {
    if (!rbipc_uintr_available()) {
        return false;
    }
    /* Per Intel SDM & Linux UINTR RFC, uipi_index is 0-based [0, 63]; index 0
     * is the first registered UITT sender entry and MUST be permitted. */
    if (target_vector >= RBIPC_UINTR_MAX_PEERS) {
        return false;
    }
#if defined(__x86_64__) || defined(_M_X64)
    /* Raw encoding for `senduipi %rax` (F3 0F C7 F0): avoids requiring
     * -muintr compiler flag while staying gated on verified CPU+kernel UINTR
     * availability. */
    __asm__ __volatile__(".byte 0xf3, 0x0f, 0xc7, 0xf0"
                         :
                         : "a"(target_vector)
                         : "memory");
    return true;
#else
    return false;
#endif
}
