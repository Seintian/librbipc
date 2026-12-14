/**
 * @file rbipc_uintr.c
 * @brief Implementation of user-space inter-processor hardware interrupts
 * (UINTR).
 *
 * @details Safe availability probe and fallback stub for Intel User Interrupts
 * (UINTR / SENDUIPI). Currently reports unavailable until mainline Linux merges
 * UINTR UITT registration syscalls, preventing \#UD / \#GP faults on hosts
 * lacking kernel UINTR support.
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

/**
 * @brief Checks if host CPU AND OS kernel support Intel User Interrupts (UINTR
 * / SENDUIPI).
 * @details CPUID.(EAX=7,ECX=0):EDX[5] alone is insufficient: executing SENDUIPI
 *          without kernel CR4.UINTR enablement and UITT registration raises
 *          \#UD or \#GP (SIGILL/SIGSEGV). Probe kernel syscall availability
 *          before reporting support.
 */
bool rbipc_uintr_available(void) {
    /* Mainline Linux does not yet merge UINTR UITT registration syscalls;
     * report unavailable until full UITT sender/receiver lifecycle is wired. */
    return false;
}

/**
 * @brief Sends a direct hardware core-to-core interrupt signal to the target
 * peer.
 * @details Executing SENDUIPI without a kernel-registered UITT entry raises
 *          \#GP(0) (SIGSEGV). Until full UITT sender/receiver registration is
 *          wired, this function safely refuses to emit SENDUIPI.
 */
bool rbipc_uintr_signal_peer(RBIPC_UNUSED_PARAM(uint64_t, target_vector)) {
    return false;
}
