/**
 * @file rbipc_mpk.h
 * @brief Intel Memory Protection Keys (MPK / PKU) hardware domain isolation
 * interfaces.
 *
 * @details Implements sub-microsecond user-space protection domain isolation
 * using hardware protection keys (MPK/PKU) and the unprivileged WRPKRU
 * instruction. Provides zero-syscall hardware memory isolation for Tier 1
 * Zero-Trust rings.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_MPK_H
#define RBIPC_MPK_H

#include "rbipc.h"
#include "rbipc_attr.h"
#include "rbipc_internal.h"
#include "rbipc_scope.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @def RBIPC_PKRU_WRITE_BIT(pkey)
 * @brief PKRU bit index that disables write access for the given protection
 * key.
 * @details The PKRU register packs two bits per key: bit (2*pkey) gates read
 *          access and bit (2*pkey+1) gates write access.
 */
#define RBIPC_PKRU_ACCESS_BIT(pkey) (1U << (2U * (uint32_t)(pkey)))
#define RBIPC_PKRU_WRITE_BIT(pkey) (1U << (2U * (uint32_t)(pkey) + 1U))

/**
 * @brief Read the current 32-bit PKRU register value.
 * @return Current thread PKRU register contents.
 */
static inline uint32_t rbipc_rdpkru(void) {
#if defined(__x86_64__)
    uint32_t eax = 0, edx = 0, ecx = 0;
    __asm__ volatile("rdpkru" : "=a"(eax), "=d"(edx) : "c"(ecx) : "memory");
    return eax;
#else
    return 0;
#endif
}

/**
 * @brief Write a new 32-bit value to the thread-local PKRU register.
 * @param[in] pkru New PKRU register configuration.
 */
static inline void rbipc_wrpkru(RBIPC_MAYBE_UNUSED uint32_t pkru) {
#if defined(__x86_64__)
    uint32_t eax = pkru;
    uint32_t edx = 0;
    uint32_t ecx = 0;
    __asm__ volatile("wrpkru" : : "a"(eax), "c"(ecx), "d"(edx) : "memory");
#endif
}

/**
 * @brief Initializes hardware MPK domain protection for an isolated ring.
 *
 * @param[in,out] ring Attached ring buffer handle.
 * @return @ref RBIPC_OK on success, error code on failure.
 */
RBIPC_NODISCARD RBIPC_INTERNAL int rbipc_mpk_init(rbipc_ring_t *ring);

/**
 * @brief Releases hardware protection keys allocated for an isolated ring.
 *
 * @param[in,out] ring Attached ring buffer handle.
 */
RBIPC_INTERNAL void rbipc_mpk_destroy(rbipc_ring_t *ring);

/**
 * @brief Ensures read access to the data ring is enabled in the calling
 *        thread's PKRU register (keeping write-disable intact).
 *
 * @details On Linux x86-64, sibling threads created before @c pkey_alloc()
 *          start with both AD=1 and WD=1 for the newly allocated protection
 *          key. Clearing AD on isolated reads prevents spurious @c SEGV_PKUERR
 *          faults in pre-existing worker/consumer threads.
 *
 * @param[in] ring Attached ring buffer handle.
 */
RBIPC_INTERNAL void rbipc_mpk_allow_read(const rbipc_ring_t *ring);

/**
 * @brief Temporarily enables write permissions to the data ring via WRPKRU (~20
 * cycles).
 *
 * @param[in] ring Attached ring buffer handle.
 */
RBIPC_INTERNAL void rbipc_mpk_allow_write(const rbipc_ring_t *ring);

/**
 * @brief Disables write permissions to the data ring via WRPKRU (read-only
 * hardware lock).
 *
 * @param[in] ring Attached ring buffer handle.
 */
RBIPC_INTERNAL void rbipc_mpk_deny_write(const rbipc_ring_t *ring);

/**
 * @brief Enter an MPK write-enabled window if @p ring is isolated.
 * @return @p ring when write access was enabled, or @c nullptr otherwise.
 */
RBIPC_INLINE const rbipc_ring_t *rbipc_mpk_scope_enter(
    const rbipc_ring_t *ring) {
    if (RBIPC_UNLIKELY(ring && ring->is_isolated)) {
        rbipc_mpk_allow_write(ring);
        return ring;
    }
    return nullptr;
}

/**
 * @brief Cleanup callback paired with @ref rbipc_mpk_scope_enter().
 */
RBIPC_INLINE void rbipc_mpk_scope_exit(const rbipc_ring_t *const *ring_ptr) {
    if (RBIPC_UNLIKELY(ring_ptr && *ring_ptr)) {
        rbipc_mpk_deny_write(*ring_ptr);
    }
}

/**
 * @brief Lexical RAII block that enables MPK write access for @p ring on entry
 *        and guarantees @ref rbipc_mpk_deny_write() on every exit path.
 */
#define RBIPC_MPK_WRITE_SCOPE(ring)                                            \
    RBIPC_SCOPE_GUARD (const rbipc_ring_t *,                                   \
                       RBIPC_SCOPE_CAT(rbipc_mpk_guard_, __LINE__),            \
                       rbipc_mpk_scope_enter(ring), rbipc_mpk_scope_exit)

#ifdef __cplusplus
}
#endif

#endif /* RBIPC_MPK_H */
