/**
 * @file rbipc_arch.h
 * @brief Unified architecture abstraction facade, OS topology queries, and
 *        hardware-accelerated Castagnoli CRC32C dispatch.
 *
 * @details Dispatches CPU-specific intrinsics to dedicated architecture headers
 *          (@ref rbipc_arch_x86.h, @ref rbipc_arch_arm64.h, and
 *          @ref rbipc_arch_generic.h) while providing portable POSIX monotonic
 *          timing, cached OS page/cache/core topology queries, and
 *          Slicing-by-8 software CRC32C fallback.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_ARCH_H
#define RBIPC_ARCH_H

#include "rbipc.h"
#include "rbipc_attr.h"
#include "rbipc_scope.h"

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <endian.h>
#include <sys/auxv.h>
#endif

/* ============================================================================
 * Monotonic Timing & OS Geometry Constants
 * ============================================================================
 */

#define RBIPC_PAGE_SIZE_DEFAULT 4096U
#define RBIPC_KB 1024ULL
#define RBIPC_PAGE_SIZE_16K 16384U
#define RBIPC_PAGE_SIZE_64K 65536U
#define RBIPC_HUGE_PAGE_32MB (32ULL * 1024ULL * 1024ULL)
#define RBIPC_HUGE_PAGE_512MB (512ULL * 1024ULL * 1024ULL)
#define RBIPC_MEMINFO_HUGEPAGESIZE_PREFIX "Hugepagesize:"
#define RBIPC_MEMINFO_HUGEPAGESIZE_PREFIX_LEN 13U

/**
 * @brief Query high-resolution POSIX CLOCK_MONOTONIC timestamp in nanoseconds.
 */
RBIPC_NODISCARD RBIPC_INLINE uint64_t rbipc_clock_monotonic_ns(void) {
    struct timespec ts = {0, 0};
    if (RBIPC_UNLIKELY(clock_gettime(CLOCK_MONOTONIC, &ts) != 0)) {
        return 0;
    }
    return ((uint64_t)ts.tv_sec * RBIPC_NSEC_PER_SEC) + (uint64_t)ts.tv_nsec;
}

/* ============================================================================
 * Architecture Backend Dispatch (x86 / ARM64 / RISC-V & Generic)
 * ============================================================================
 */

#include "rbipc_arch_generic.h"
#include "rbipc_arch_x86.h"
#include "rbipc_arch_arm64.h"

/* ============================================================================
 * Cached OS Memory & Cache Topology Queries
 * ============================================================================
 */

/**
 * @brief Query system virtual memory page size with atomic process-local
 *        caching.
 */
RBIPC_NODISCARD RBIPC_INLINE size_t rbipc_page_size(void) {
    static RBIPC_ATOMIC(size_t) s_page_size = 0;
    size_t ps = atomic_load_explicit(&s_page_size, memory_order_acquire);
    if (RBIPC_LIKELY(ps != 0)) {
        return ps;
    }
#if defined(__linux__)
    unsigned long aux_ps = getauxval(AT_PAGESZ);
    if (aux_ps > 0) {
        ps = (size_t)aux_ps;
    }
#endif
    if (ps == 0) {
        long raw = sysconf(_SC_PAGESIZE);
        ps = (raw > 0) ? (size_t)raw : RBIPC_PAGE_SIZE_DEFAULT;
    }
    atomic_store_explicit(&s_page_size, ps, memory_order_release);
    return ps;
}

/**
 * @brief Query system default HugeTLB page size in bytes.
 */
RBIPC_NODISCARD RBIPC_INLINE size_t rbipc_huge_page_size(void) {
    static RBIPC_ATOMIC(size_t) s_huge_page_size = 0;
    size_t hps = atomic_load_explicit(&s_huge_page_size, memory_order_acquire);
    if (RBIPC_LIKELY(hps != 0)) {
        return hps;
    }
    RBIPC_ERRNO_SCOPE () {
        FILE *fp = fopen("/proc/meminfo", "r");
        if (fp) {
            char line[128];
            while (fgets(line, sizeof(line), fp)) {
                if (strncmp(line, RBIPC_MEMINFO_HUGEPAGESIZE_PREFIX,
                            RBIPC_MEMINFO_HUGEPAGESIZE_PREFIX_LEN) == 0) {
                    errno = 0;
                    char *end = nullptr;
                    unsigned long kb = strtoul(
                        line + RBIPC_MEMINFO_HUGEPAGESIZE_PREFIX_LEN, &end, 10);

                    if (errno != ERANGE &&
                        end != (line + RBIPC_MEMINFO_HUGEPAGESIZE_PREFIX_LEN) &&
                        *end != '\0') {
                        char *unit = end;
                        while (*unit == ' ' || *unit == '\t') {
                            ++unit;
                        }
                        if ((unit[0] == 'k' || unit[0] == 'K') &&
                            unit[1] == 'B' &&
                            (unit[2] == '\0' || unit[2] == '\n' ||
                             unit[2] == '\r') &&
                            kb > 0UL && kb <= (SIZE_MAX >> 10UL)) {
                            hps = (size_t)kb * RBIPC_KB;
                            break;
                        }
                    }
                }
            }
            fclose(fp);
        }
    }
    if (hps == 0) {
        size_t base_ps = rbipc_page_size();
        if (base_ps >= RBIPC_PAGE_SIZE_64K) {
            hps = RBIPC_HUGE_PAGE_512MB;
        } else if (base_ps >= RBIPC_PAGE_SIZE_16K) {
            hps = RBIPC_HUGE_PAGE_32MB;
        } else {
            hps = RBIPC_HUGE_PAGE_2MB;
        }
    }
    atomic_store_explicit(&s_huge_page_size, hps, memory_order_release);
    return hps;
}

/**
 * @brief Query physical L1 data cache line size in bytes.
 */
RBIPC_NODISCARD RBIPC_INLINE size_t rbipc_cache_line_size(void) {
    static RBIPC_ATOMIC(size_t) s_cache_line = 0;
    size_t cls = atomic_load_explicit(&s_cache_line, memory_order_acquire);
    if (RBIPC_LIKELY(cls != 0)) {
        return cls;
    }
#if defined(__linux__) && defined(AT_DCACHEBSIZE)
    unsigned long aux_cls = getauxval(AT_DCACHEBSIZE);
    if (aux_cls > 0) {
        cls = (size_t)aux_cls;
    }
#endif
    if (cls == 0) {
#ifdef _SC_LEVEL1_DCACHE_LINESIZE
        long conf = sysconf(_SC_LEVEL1_DCACHE_LINESIZE);
        cls = (conf > 0) ? (size_t)conf : RBIPC_CACHE_LINE;
#else
        cls = RBIPC_CACHE_LINE;
#endif
    }
    atomic_store_explicit(&s_cache_line, cls, memory_order_release);
    return cls;
}

/**
 * @brief Query L2 cache size in bytes (returns 0 when unavailable).
 */
RBIPC_NODISCARD RBIPC_INLINE size_t rbipc_l2_cache_size(void) {
    static RBIPC_ATOMIC(int64_t) s_l2 = -1;
    int64_t l2 = atomic_load_explicit(&s_l2, memory_order_acquire);
    if (RBIPC_LIKELY(l2 >= 0)) {
        return (size_t)l2;
    }
#ifdef _SC_LEVEL2_CACHE_SIZE
    long raw = sysconf(_SC_LEVEL2_CACHE_SIZE);
    int64_t val = (raw > 0) ? (int64_t)raw : 0;
#else
    int64_t val = 0;
#endif
    atomic_store_explicit(&s_l2, val, memory_order_release);
    return (size_t)val;
}

/**
 * @brief Query L3 (last-level) cache size in bytes (returns 0 if unavailable).
 */
RBIPC_NODISCARD RBIPC_INLINE size_t rbipc_l3_cache_size(void) {
    static RBIPC_ATOMIC(int64_t) s_l3 = -1;
    int64_t l3 = atomic_load_explicit(&s_l3, memory_order_acquire);
    if (RBIPC_LIKELY(l3 >= 0)) {
        return (size_t)l3;
    }
#ifdef _SC_LEVEL3_CACHE_SIZE
    long raw = sysconf(_SC_LEVEL3_CACHE_SIZE);
    int64_t val = (raw > 0) ? (int64_t)raw : 0;
#else
    int64_t val = 0;
#endif
    atomic_store_explicit(&s_l3, val, memory_order_release);
    return (size_t)val;
}

/**
 * @brief Query number of online processors (falls back to 1).
 */
RBIPC_NODISCARD RBIPC_INLINE uint32_t rbipc_online_cores(void) {
    static RBIPC_ATOMIC(uint32_t) s_cores = 0;
    uint32_t cores = atomic_load_explicit(&s_cores, memory_order_acquire);
    if (RBIPC_LIKELY(cores != 0)) {
        return cores;
    }
    long raw = sysconf(_SC_NPROCESSORS_ONLN);
    cores = (raw > 0) ? (uint32_t)raw : 1U;
    atomic_store_explicit(&s_cores, cores, memory_order_release);
    return cores;
}

/* ============================================================================
 * Checksum & Hardware-Accelerated CRC32C (Castagnoli 0x82F63B78)
 * ============================================================================
 */

#include "rbipc_crc32c_tables.h"

/**
 * @brief Software CRC32C fallback via Kounavis & Berry Slicing-by-8.
 *
 * @details Processes 8 bytes per iteration using 8 independent L1-resident
 *          256-entry lookup tables (8 KiB total) to break intra-iteration
 *          dependency chains on superscalar pipelines.
 */
static inline uint32_t rbipc_crc32c_sw(uint32_t crc, const void *data,
                                       size_t len) {
    const uint8_t *p = (const uint8_t *)data;

    while (len >= 8) {
        uint32_t one = crc ^ rbipc_load_le32(p);
        uint32_t two = rbipc_load_le32(p + 4);
        crc = rbipc_crc32c_table[7][one & 0xFFU] ^
              rbipc_crc32c_table[6][(one >> 8U) & 0xFFU] ^
              rbipc_crc32c_table[5][(one >> 16U) & 0xFFU] ^
              rbipc_crc32c_table[4][one >> 24U] ^
              rbipc_crc32c_table[3][two & 0xFFU] ^
              rbipc_crc32c_table[2][(two >> 8U) & 0xFFU] ^
              rbipc_crc32c_table[1][(two >> 16U) & 0xFFU] ^
              rbipc_crc32c_table[0][two >> 24U];
        p += 8;
        len -= 8;
    }

    while (len > 0) {
        crc = rbipc_crc32c_table[0][(crc ^ *p++) & 0xFFU] ^ (crc >> 8U);
        len--;
    }

    return crc;
}

/**
 * @brief Query whether hardware-accelerated CRC32C is available on the host.
 */
RBIPC_NODISCARD RBIPC_INLINE bool rbipc_cpu_has_crc32c(void) {
#if defined(__x86_64__) || defined(__i386__)
    return __builtin_cpu_supports("sse4.2") != 0;
#elif defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
    return true;
#else
    return false;
#endif
}

/**
 * @brief Incremental Castagnoli CRC32C update with hardware ISA dispatch.
 */
RBIPC_INLINE RBIPC_PURE uint32_t rbipc_crc32c_update(uint32_t crc,
                                                     const void *data,
                                                     size_t len) {
#if defined(__x86_64__) || defined(__i386__)
    if (RBIPC_LIKELY(rbipc_cpu_has_crc32c())) {
        return rbipc_crc32c_sse42(crc, data, len);
    }
#elif defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
    return rbipc_crc32c_arm(crc, data, len);
#endif
    return rbipc_crc32c_sw(crc, data, len);
}

/**
 * @brief Compute RFC 3720 Castagnoli CRC32C over @p data.
 */
RBIPC_INLINE RBIPC_PURE uint32_t rbipc_crc32c(const void *data, size_t len) {
    return ~rbipc_crc32c_update(0xFFFFFFFFU, data, len);
}

#endif /* RBIPC_ARCH_H */
