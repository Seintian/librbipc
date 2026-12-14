/**
 * @file rbipc_hardware.h
 * @brief Dynamic hardware topology discovery, page geometry, and
 * microarchitectural calibration.
 *
 * @details Discovers CPU cache hierarchy, page sizes, HugeTLB configurations,
 *          and microarchitectural timing parameters dynamically at runtime with
 * zero-overhead atomic caching on subsequent accesses.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_HARDWARE_H
#define RBIPC_HARDWARE_H

#include "rbipc.h"
#include "rbipc_attr.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @def RBIPC_TSC_CRYSTAL_24MHZ
 * @brief Nominal TSC crystal frequency (Hz) on client Intel Core processors.
 */
#define RBIPC_TSC_CRYSTAL_24MHZ 24000000ULL

/**
 * @def RBIPC_TSC_FALLBACK_GHZ
 * @brief Fallback TSC frequency (GHz) when no detection method succeeds.
 */
#define RBIPC_TSC_FALLBACK_GHZ 3U

/**
 * @def RBIPC_TSC_CALIBRATION_LOOPS
 * @brief PAUSE iterations used to calibrate TSC frequency against
 * CLOCK_MONOTONIC.
 */
#define RBIPC_TSC_CALIBRATION_LOOPS 2000

/**
 * @def RBIPC_TSC_FREQ_SYSFS
 * @brief sysfs file exposing the TSC frequency in kHz.
 */
#define RBIPC_TSC_FREQ_SYSFS "/sys/devices/system/cpu/cpu0/tsc_freq_khz"

/**
 * @def RBIPC_STREAM_THRESHOLD_FLOOR
 * @brief Minimum non-temporal streaming threshold (bytes) to avoid L1/L2
 * thrashing.
 */
#define RBIPC_STREAM_THRESHOLD_FLOOR (256ULL * 1024ULL)

/**
 * @def RBIPC_L3_FRACTION_NUM
 * @brief Numerator of the L3 fraction used for the streaming threshold.
 */
#define RBIPC_L3_FRACTION_NUM 3U

/**
 * @def RBIPC_L3_FRACTION_DEN
 * @brief Denominator of the L3 fraction used for the streaming threshold.
 */
#define RBIPC_L3_FRACTION_DEN 4U

/**
 * @brief Initialize and retrieve process-cached hardware profile.
 * Zero-overhead atomic acquire on fast path.
 */
RBIPC_NODISCARD RBIPC_API const rbipc_hardware_profile_t *
rbipc_get_hardware_profile(void);

/**
 * @brief Internal high-precision TSC frequency in kHz (avoids integer-GHz
 *        quantization error in WAITPKG UMWAIT deadlines).
 */
RBIPC_NODISCARD RBIPC_INTERNAL RBIPC_LEAF uint64_t rbipc_tsc_freq_khz(void);

#ifdef __cplusplus
}
#endif

#endif /* RBIPC_HARDWARE_H */
