/**
 * @file rbipc_arch_x86.h
 * @brief x86 and x86_64 CPUID feature bits, TSC, WAITPKG, PAUSE, and SSE4.2
 *        CRC32C hardware intrinsics.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_ARCH_X86_H
#define RBIPC_ARCH_X86_H

#include "rbipc_arch_generic.h"
#include "rbipc_attr.h"

#include <stddef.h>
#include <stdint.h>

/** @brief CPUID leaf 7, ECX bit 5: Intel WAITPKG (UMONITOR/UMWAIT/TPAUSE). */
#define RBIPC_CPUID_ECX_WAITPKG_BIT (1U << 5U)

/** @brief CPUID leaf 7, ECX bit 3: Protection Keys for User pages (PKU). */
#define RBIPC_CPUID_ECX_PKU_BIT (1U << 3U)

/** @brief CPUID leaf 7, ECX bit 4: OS has enabled CR4.PKE (OSPKE). */
#define RBIPC_CPUID_ECX_OSPKE_BIT (1U << 4U)

/** @brief CPUID leaf 7, ECX bit 27: MOVDIR64B instruction. */
#define RBIPC_CPUID_ECX_MOVDIR64B_BIT (1U << 27U)

/** @brief CPUID leaf 7, ECX bit 29: ENQCMD/ENQCMDS instructions. */
#define RBIPC_CPUID_ECX_ENQCMD_BIT (1U << 29U)

/** @brief CPUID leaf 7, EBX bit 24: CLWB (cache line write back). */
#define RBIPC_CPUID_EBX_CLWB_BIT (1U << 24U)

/** @brief CPUID leaf 7, EBX bit 23: CLFLUSHOPT instruction. */
#define RBIPC_CPUID_EBX_CLFLUSHOPT_BIT (1U << 23U)

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) ||             \
    defined(_M_IX86)

#include <cpuid.h>
#include <immintrin.h>
#include <x86intrin.h>

/**
 * @brief Read the x86 Time-Stamp Counter (TSC).
 */
RBIPC_NODISCARD RBIPC_INLINE uint64_t rbipc_rdtsc(void) {
    return __rdtsc();
}

/** @brief Process-wide cached WAITPKG probe state (-1=uninit, 0=no, 1=yes). */
extern RBIPC_INTERNAL RBIPC_ATOMIC(int) rbipc_g_cpu_waitpkg;

/**
 * @brief Dynamic CPUID check for Intel WAITPKG (UMONITOR/UMWAIT/TPAUSE).
 */
RBIPC_NODISCARD RBIPC_INLINE bool rbipc_cpu_has_waitpkg(void) {
    int c = atomic_load_explicit(&rbipc_g_cpu_waitpkg, memory_order_acquire);
    if (RBIPC_LIKELY(c != -1)) {
        return c == 1;
    }
    unsigned int eax = 0;
    unsigned int ebx = 0;
    unsigned int ecx = 0;
    unsigned int edx = 0;
    int res = 0;
    if (__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) {
        res = ((ecx & RBIPC_CPUID_ECX_WAITPKG_BIT) != 0U) ? 1 : 0;
    }
    atomic_store_explicit(&rbipc_g_cpu_waitpkg, res, memory_order_release);
    return res == 1;
}

/**
 * @brief Arm processor hardware address monitor on @p addr.
 */
RBIPC_INLINE void rbipc_cpu_umonitor(const void *addr) {
    __asm__ __volatile__("umonitor %0" ::"r"(addr) : "memory");
}

/**
 * @brief Enter low-power user-mode substate C0.1 or C0.2 until @p tsc_deadline
 *        or monitored cache-line invalidation.
 */
RBIPC_INLINE uint8_t rbipc_cpu_umwait(uint32_t state, uint64_t tsc_deadline) {
    uint8_t cf = 0;
    __asm__ __volatile__("umwait %1"
                         : "=@ccc"(cf)
                         : "r"(state), "a"((uint32_t)tsc_deadline),
                           "d"((uint32_t)(tsc_deadline >> 32U))
                         : "memory");
    return cf;
}

/**
 * @brief Emit x86 PAUSE hint to de-pipeline spin-wait memory-order violations.
 */
RBIPC_INLINE void rbipc_cpu_pause(void) {
    _mm_pause();
}

/**
 * @brief Hardware-accelerated CRC32C using x86 SSE4.2 CRC32 instructions.
 */
__attribute__((target("sse4.2"))) static inline uint32_t rbipc_crc32c_sse42(
    uint32_t crc, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
#if defined(__x86_64__)
    while (len >= 8) {
        uint64_t val = rbipc_load_le64(p);
        crc = (uint32_t)__builtin_ia32_crc32di(crc, val);
        p += 8;
        len -= 8;
    }
#endif
    while (len >= 4) {
        uint32_t val = rbipc_load_le32(p);
        crc = __builtin_ia32_crc32si(crc, val);
        p += 4;
        len -= 4;
    }
    if (len >= 2) {
        uint16_t val = rbipc_load_le16(p);
        crc = __builtin_ia32_crc32hi(crc, val);
        p += 2;
        len -= 2;
    }
    if (len > 0) {
        crc = __builtin_ia32_crc32qi(crc, *p);
    }
    return crc;
}

#endif /* x86 / x86_64 */

#endif /* RBIPC_ARCH_X86_H */
