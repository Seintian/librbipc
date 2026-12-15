/**
 * @file rbipc_arch_arm64.h
 * @brief ARM64 / ARM hardware primitives: CNTVCT/CNTFRQ, FEAT_WFxT, YIELD,
 *        and ARMv8-A CRC32C instructions.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_ARCH_ARM64_H
#define RBIPC_ARCH_ARM64_H

#include "rbipc_arch_generic.h"
#include "rbipc_attr.h"

#include <stddef.h>
#include <stdint.h>
#if defined(__linux__)
#include <sys/auxv.h>
#endif

#if defined(__aarch64__)

#ifndef HWCAP2_WFXT
#define HWCAP2_WFXT (1UL << 31)
#endif

/** @brief Process-wide cached FEAT_WFxT probe state (-1=uninit, 0=no, 1=yes).
 */
extern RBIPC_INTERNAL RBIPC_ATOMIC(int) rbipc_g_cpu_wfxt;

/**
 * @brief Dynamic runtime check for ARM64 FEAT_WFxT (WFET instruction).
 */
RBIPC_NODISCARD RBIPC_INLINE bool rbipc_cpu_has_wfxt(void) {
    int c = atomic_load_explicit(&rbipc_g_cpu_wfxt, memory_order_acquire);
    if (RBIPC_LIKELY(c != -1)) {
        return c == 1;
    }
    unsigned long hwcap2 = getauxval(AT_HWCAP2);
    int res = ((hwcap2 & HWCAP2_WFXT) != 0) ? 1 : 0;
    atomic_store_explicit(&rbipc_g_cpu_wfxt, res, memory_order_release);
    return res == 1;
}

/**
 * @brief Read ARM64 virtual system counter frequency (CNTFRQ_EL0) in Hz.
 */
RBIPC_NODISCARD RBIPC_INLINE uint64_t rbipc_arm_cntfrq(void) {
    uint64_t freq = 0;
    __asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(freq));
    return freq;
}

/**
 * @brief Read ARM64 virtual system counter (CNTVCT_EL0).
 */
RBIPC_NODISCARD RBIPC_INLINE uint64_t rbipc_arm_cntvct(void) {
    uint64_t cnt = 0;
    __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(cnt));
    return cnt;
}

#if defined(__ARM_FEATURE_CRC32)
/**
 * @brief Hardware-accelerated CRC32C using ARMv8-A CRC32 instructions.
 */
static inline uint32_t rbipc_crc32c_arm(uint32_t crc, const void *data,
                                        size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    while (len >= 8) {
        uint64_t val = rbipc_load_le64(p);
        crc = __builtin_arm_crc32cd(crc, val);
        p += 8;
        len -= 8;
    }
    if (len >= 4) {
        uint32_t val = rbipc_load_le32(p);
        crc = __builtin_arm_crc32cw(crc, val);
        p += 4;
        len -= 4;
    }
    if (len >= 2) {
        uint16_t val = rbipc_load_le16(p);
        crc = __builtin_arm_crc32ch(crc, val);
        p += 2;
        len -= 2;
    }
    if (len > 0) {
        crc = __builtin_arm_crc32cb(crc, *p);
    }
    return crc;
}
#endif /* __ARM_FEATURE_CRC32 */

#endif /* __aarch64__ */

#if defined(__aarch64__) || defined(__arm__)
/**
 * @brief Emit ARM YIELD hint (HINT #1) without pipeline-flushing ISB overhead.
 */
RBIPC_INLINE void rbipc_cpu_pause(void) {
    __asm__ __volatile__("yield\n" ::: "memory");
}
#endif

#endif /* RBIPC_ARCH_ARM64_H */
