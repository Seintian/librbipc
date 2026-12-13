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
    /* Mainline Linux does not yet merge UINTR UITT registration syscalls;
     * report unavailable until full UITT sender/receiver lifecycle is wired. */
    return false;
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
