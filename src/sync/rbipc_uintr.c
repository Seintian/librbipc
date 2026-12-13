/**
 * @file rbipc_uintr.c
 * @brief Implementation of user-space inter-processor hardware interrupts
 * (UINTR).
 *
 * @details Detects CPUID UINTR support and issues direct SENDUIPI hardware
 * signaling for sub-100ns consumer wakeup in the hybrid progressive wait
 * ladder.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc.h"
#include "rbipc_uintr.h"
#include "rbipc_arch.h"

#if defined(__x86_64__)
#include <cpuid.h>
#include <errno.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

/**
 * @brief Checks if host CPU AND OS kernel support Intel User Interrupts (UINTR
 * / SENDUIPI).
 * @details CPUID.(EAX=7,ECX=0):EDX[5] alone is insufficient: executing SENDUIPI
 *          without kernel CR4.UINTR enablement and UITT registration raises #UD
 *          or #GP (SIGILL/SIGSEGV). Probe kernel syscall availability before
 *          reporting support.
 */
bool rbipc_uintr_available(void) {
#if defined(__x86_64__)
    static _Atomic int cached = -1;
    const int cd = atomic_load_explicit(&cached, memory_order_relaxed);
    if (cd != -1) {
        return cd == 1;
    }

    unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
    bool supported = false;
    if (__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) {
        /* EDX bit 5: UINTR (User Interrupts) */
        if (edx & RBIPC_CPUID_EDX_UINTR_BIT) {
#if defined(__NR_uintr_register_sender)
            long rc = syscall(__NR_uintr_register_sender, -1, 0);
            if (rc >= 0 || (errno != ENOSYS && errno != EOPNOTSUPP)) {
                supported = true;
            }
#endif
        }
    }

    atomic_store_explicit(&cached, supported ? 1 : 0, memory_order_relaxed);
    return supported;
#else
    return false;
#endif
}

/**
 * @brief Sends a direct hardware core-to-core interrupt signal to the target
 * peer.
 * @details Executing SENDUIPI without a kernel-registered UITT entry raises
 *          #GP(0) (SIGSEGV). Until full UITT sender/receiver registration is
 *          wired, this function safely refuses to emit SENDUIPI.
 */
bool rbipc_uintr_signal_peer(uint64_t target_vector) {
    (void)target_vector;
    return false;
}
