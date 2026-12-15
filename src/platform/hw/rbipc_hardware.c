/**
 * @file rbipc_hardware.c
 * @brief Implementation of dynamic hardware topology discovery and calibration.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc_hardware.h"
#include "rbipc_arch.h"
#include "rbipc_dma.h"
#include "rbipc_math.h"
#include "rbipc_sync.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

#if defined(__linux__)
#include <sys/auxv.h>
#endif

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) ||             \
    defined(_M_IX86)
#include <cpuid.h>
#endif

static rbipc_hardware_profile_t s_profile;
static uint64_t s_tsc_freq_khz = 0;
static RBIPC_ATOMIC(int)
    s_profile_state = 0; /* 0 = uninit, 1 = initializing, 2 = ready */

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) ||             \
    defined(_M_IX86)
RBIPC_INTERNAL RBIPC_ATOMIC(int) rbipc_g_cpu_waitpkg = -1;
#elif defined(__aarch64__)
RBIPC_INTERNAL RBIPC_ATOMIC(int) rbipc_g_cpu_wfxt = -1;
#endif

static uint64_t rbipc_detect_tsc_freq_khz(void) {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) ||             \
    defined(_M_IX86)
    /* Method 1: CPUID Leaf 0x15 (Crystal Clock Frequency & Ratio) */
    unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
    if (__get_cpuid(0x15, &eax, &ebx, &ecx, &edx) && eax > 0 && ebx > 0) {
        uint64_t crystal = ecx;
        if (crystal == 0) {
            crystal = RBIPC_TSC_CRYSTAL_24MHZ;
        }
        uint64_t tsc_hz = (crystal * (uint64_t)ebx) / (uint64_t)eax;
        if (tsc_hz >= 1000ULL) {
            return tsc_hz / 1000ULL;
        }
    }

    /* Method 2: CPUID Leaf 0x16 (Processor Base Frequency in MHz) */
    if (__get_cpuid(0x16, &eax, &ebx, &ecx, &edx) && eax > 0) {
        return (uint64_t)eax * 1000ULL;
    }

    /* Method 3: Linux sysfs tsc_freq_khz */
    FILE *f = fopen(RBIPC_TSC_FREQ_SYSFS, "r");
    if (f) {
        char buf[64];
        if (fgets(buf, sizeof(buf), f)) {
            char *endptr = nullptr;
            uint64_t khz = strtoull(buf, &endptr, 10);
            fclose(f);
            if (khz > 0) {
                return khz;
            }
        } else {
            fclose(f);
        }
    }

    /* Method 4: Calibrate against CLOCK_MONOTONIC with memory barriers */
    uint64_t t1_ns = rbipc_clock_monotonic_ns();
    __asm__ __volatile__("lfence" ::: "memory");
    uint64_t tsc1 = rbipc_rdtsc();
    __asm__ __volatile__("lfence" ::: "memory");

    for (volatile int i = 0; i < RBIPC_TSC_CALIBRATION_LOOPS; i++) {
        rbipc_cpu_pause();
    }

    __asm__ __volatile__("lfence" ::: "memory");
    uint64_t tsc2 = rbipc_rdtsc();
    __asm__ __volatile__("lfence" ::: "memory");
    uint64_t t2_ns = rbipc_clock_monotonic_ns();

    if (t2_ns > t1_ns && tsc2 > tsc1) {
        uint64_t elapsed_ns = t2_ns - t1_ns;
        uint64_t khz = ((tsc2 - tsc1) * 1000000ULL) / elapsed_ns;
        if (khz > 0) {
            return khz;
        }
    }

    /* Fallback: 3 GHz */
    return (uint64_t)RBIPC_TSC_FALLBACK_GHZ * 1000000ULL;
#elif defined(__aarch64__)
    uint64_t freq = rbipc_arm_cntfrq();
    return (freq >= 1000ULL) ? (freq / 1000ULL) : 1000000ULL;
#else
    return 1000000ULL;
#endif
}

/**
 * @brief Dynamically calibrate the microarchitectural PAUSE spin budget.
 * @details Warms up the execution core briefly, measures actual PAUSE
 *          instruction latency against CLOCK_MONOTONIC over 256 iterations,
 *          and computes the iteration count targeting ~1,000 ns of micro-spin,
 *          clamped to [32, 256]. The floor of 32 protects high-Turbo CPUs
 *          running under a powersave governor from under-calibrating at idle
 *          clock (e.g. 0.8-1.7 GHz) before ramping to 5+ GHz.
 */
static uint32_t rbipc_detect_spin_count(void) {
    const uint32_t warmup_iters = 64U;
    const uint32_t probe_iters = 256U;
    const uint64_t target_spin_ns = 1000ULL;
    for (uint32_t i = 0; i < warmup_iters; ++i) {
        rbipc_cpu_pause();
    }
    uint64_t t0 = rbipc_clock_monotonic_ns();
    for (uint32_t i = 0; i < probe_iters; ++i) {
        rbipc_cpu_pause();
    }
    uint64_t t1 = rbipc_clock_monotonic_ns();
    if (t1 > t0) {
        uint64_t elapsed_ns = t1 - t0;
        /* spin = round(target_spin_ns * probe_iters / elapsed_ns) */
        uint64_t computed =
            (target_spin_ns * (uint64_t)probe_iters + (elapsed_ns / 2ULL)) /
            elapsed_ns;
        if (computed < 32ULL) {
            return 32U;
        }
        if (computed > 256ULL) {
            return 256U;
        }
        return (uint32_t)computed;
    }
    return RBIPC_SPIN_COUNT_DEFAULT;
}

/**
 * @brief Compute the optimal non-temporal streaming threshold from cache sizes.
 * @details Uses 3/4 of L3 when present, else L2, with a 256 KB floor to avoid
 *          L1/L2 thrashing.
 */
static size_t rbipc_detect_stream_threshold(size_t l2, size_t l3) {
    size_t st = 0;
    if (l3 > 0) {
        size_t scaled = 0;
        if (RBIPC_CKD_MUL(&scaled, l3, (size_t)RBIPC_L3_FRACTION_NUM)) {
            st = (l3 / RBIPC_L3_FRACTION_DEN) * RBIPC_L3_FRACTION_NUM;
        } else {
            st = scaled / RBIPC_L3_FRACTION_DEN;
        }
    } else if (l2 > 0) {
        st = l2;
    }
    if (st < RBIPC_STREAM_THRESHOLD_FLOOR) {
        st = RBIPC_STREAM_THRESHOLD_FLOOR;
    }
    return st;
}

/**
 * @brief Parse a base-10 unsigned environment override into @p out.
 * @details Returns true only when the variable is present, non-empty, and the
 *          entire string parses as a valid uint64 (rejecting trailing garbage
 *          and overflow via errno==ERANGE). Absent, empty, or malformed values
 *          leave @p out untouched and return false.
 */
static bool rbipc_env_u64(const char *name, uint64_t *out) {
    const char *val = getenv(name);
    if (!val || val[0] == '\0') {
        return false;
    }
    /* Reject leading whitespace or negative signs (strtoull silently wraps
     * negative numbers to UINT64_MAX - n). */
    if (val[0] < '0' || val[0] > '9') {
        return false;
    }
    errno = 0;
    char *end = nullptr;
    unsigned long long parsed = strtoull(val, &end, 10);
    if (errno == ERANGE || end == val || *end != '\0') {
        return false;
    }
    *out = (uint64_t)parsed;
    return true;
}

/**
 * @brief Apply optional RBIPC_SIMULATE_* environment overrides for
 * benchmarking.
 */
static void rbipc_profile_apply_env_overrides(void) {
    uint64_t v = 0;
    if (rbipc_env_u64("RBIPC_SIMULATE_PAGE_SIZE", &v) && v > 0 &&
        (v & (v - 1ULL)) == 0) {
        s_profile.page_size = (size_t)v;
    }
    if (rbipc_env_u64("RBIPC_SIMULATE_HUGE_PAGE_SIZE", &v) && v > 0 &&
        (v & (v - 1ULL)) == 0) {
        s_profile.huge_page_size = (size_t)v;
    }
    if (rbipc_env_u64("RBIPC_SIMULATE_L3_CACHE_SIZE", &v)) {
        s_profile.l3_cache_size = (size_t)v;
        s_profile.stream_threshold = rbipc_detect_stream_threshold(
            s_profile.l2_cache_size, s_profile.l3_cache_size);
    }
    if (rbipc_env_u64("RBIPC_SIMULATE_ONLINE_CORES", &v) && v > 0 &&
        v <= UINT32_MAX) {
        s_profile.online_cores = (uint32_t)v;
    }
    if (rbipc_env_u64("RBIPC_SIMULATE_SPIN_COUNT", &v) && v <= UINT32_MAX) {
        s_profile.calibrated_spin_count = (uint32_t)v;
    }
    if (rbipc_env_u64("RBIPC_SIMULATE_TSC_FREQ", &v) && v > 0) {
        s_profile.tsc_ticks_per_ns = v;
        s_tsc_freq_khz = v * 1000000ULL;
    }
}

static void rbipc_hardware_profile_init(void) {
    /* Reuse the cached arch.h accessors instead of re-probing the kernel. */
    s_profile.page_size = rbipc_page_size();
    s_profile.cache_line_size = rbipc_cache_line_size();
    s_profile.destructive_size = (s_profile.cache_line_size < RBIPC_CACHE_LINE)
                                     ? RBIPC_CACHE_LINE
                                     : s_profile.cache_line_size;
    s_profile.huge_page_size = rbipc_huge_page_size();

    /* Cache hierarchy (L2 and L3) via centralized cached accessors. */
    s_profile.l2_cache_size = rbipc_l2_cache_size();
    s_profile.l3_cache_size = rbipc_l3_cache_size();

    /* Optimal non-temporal streaming threshold. */
    s_profile.stream_threshold = rbipc_detect_stream_threshold(
        s_profile.l2_cache_size, s_profile.l3_cache_size);

    /* Intel DSA DMA offload threshold (16 KB break-even). */
    s_profile.dma_offload_threshold = RBIPC_DMA_OFFLOAD_THRESHOLD;

    /* Online processors via centralized cached accessor. */
    s_profile.online_cores = rbipc_online_cores();

    /* Microarchitectural spin budget. */
    s_profile.calibrated_spin_count = rbipc_detect_spin_count();

    /* TSC / timer frequency in kHz and rounded ticks per nanosecond. */
    s_tsc_freq_khz = rbipc_detect_tsc_freq_khz();
    uint64_t rounded_ghz = (s_tsc_freq_khz + 500000ULL) / 1000000ULL;
    s_profile.tsc_ticks_per_ns = (rounded_ghz > 0) ? rounded_ghz : 1ULL;

    /* Optional test / benchmark simulation overrides. */
    rbipc_profile_apply_env_overrides();
}

RBIPC_LEAF
uint64_t rbipc_tsc_freq_khz(void) {
    const rbipc_hardware_profile_t *prof = rbipc_get_hardware_profile();
    return (prof && s_tsc_freq_khz > 0) ? s_tsc_freq_khz : 1000000ULL;
}

RBIPC_LEAF
const rbipc_hardware_profile_t *rbipc_get_hardware_profile(void) {
    int state = atomic_load_explicit(&s_profile_state, memory_order_acquire);
    if (RBIPC_LIKELY(state == 2)) {
        return &s_profile;
    }

    int expected = 0;
    if (atomic_compare_exchange_strong_explicit(&s_profile_state, &expected, 1,
                                                memory_order_acq_rel,
                                                memory_order_acquire)) {
        rbipc_hardware_profile_init();
        atomic_store_explicit(&s_profile_state, 2, memory_order_release);
    } else {
        while (atomic_load_explicit(&s_profile_state, memory_order_acquire) !=
               2) {
            rbipc_cpu_pause();
        }
    }

    return &s_profile;
}
