/**
 * @file rbipc_arch_generic.h
 * @brief Portable little-endian loaders and RISC-V / generic CPU fallbacks.
 *
 * @details Provides strict-aliasing-safe unaligned little-endian loads for
 *          CRC32C and portable fallbacks for architectures without dedicated
 *          x86 or ARM64 backends (including RISC-V @c Zihintpause).
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_ARCH_GENERIC_H
#define RBIPC_ARCH_GENERIC_H

#include "rbipc_attr.h"

#include <stdint.h>
#include <string.h>
#if defined(__linux__)
#include <endian.h>
#endif

/**
 * @brief Strict-aliasing-safe unaligned 64-bit little-endian load.
 */
RBIPC_INLINE uint64_t rbipc_load_le64(const uint8_t *p) {
    uint64_t v = 0;
    memcpy(&v, p, sizeof(v));
    return le64toh(v);
}

/**
 * @brief Strict-aliasing-safe unaligned 32-bit little-endian load.
 */
RBIPC_INLINE uint32_t rbipc_load_le32(const uint8_t *p) {
    uint32_t v = 0;
    memcpy(&v, p, sizeof(v));
    return le32toh(v);
}

/**
 * @brief Strict-aliasing-safe unaligned 16-bit little-endian load.
 */
RBIPC_INLINE uint16_t rbipc_load_le16(const uint8_t *p) {
    uint16_t v = 0;
    memcpy(&v, p, sizeof(v));
    return le16toh(v);
}

#if !defined(__x86_64__) && !defined(_M_X64) && !defined(__i386__) &&          \
    !defined(_M_IX86)

RBIPC_NODISCARD RBIPC_INLINE uint64_t rbipc_rdtsc(void) {
    return rbipc_clock_monotonic_ns();
}

RBIPC_NODISCARD RBIPC_INLINE bool rbipc_cpu_has_waitpkg(void) {
    return false;
}

#endif

#if !defined(__aarch64__)

RBIPC_NODISCARD RBIPC_INLINE bool rbipc_cpu_has_wfxt(void) {
    return false;
}

#endif

#if !defined(__x86_64__) && !defined(_M_X64) && !defined(__i386__) &&          \
    !defined(_M_IX86) && !defined(__aarch64__) && !defined(__arm__)

/**
 * @brief Emit a spin-wait pause hint on RISC-V or generic architectures.
 */
RBIPC_INLINE void rbipc_cpu_pause(void) {
#if defined(__riscv)
#if defined(__riscv_zihintpause)
    __asm__ __volatile__("pause\n" ::: "memory");
#else
    /* Portable Zihintpause encoding (executes as NOP on base rv64gc). */
    __asm__ __volatile__(".long 0x0100000f\n" ::: "memory");
#endif
#else
    __asm__ __volatile__("" ::: "memory");
#endif
}

#endif

#endif /* RBIPC_ARCH_GENERIC_H */
