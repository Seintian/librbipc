/**
 * @file rbipc_mpk.c
 * @brief Implementation of Intel Memory Protection Keys (MPK / PKU) hardware
 * domain isolation.
 *
 * @details Manages hardware protection domains via pkey_alloc, pkey_mprotect,
 *          and direct WRPKRU register manipulation for zero-trust slot
 * isolation.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc.h"
#include "rbipc_internal.h"
#include "rbipc_mpk.h"
#include "rbipc_vmem.h"
#include "rbipc_arch.h"

#include <errno.h>
#include <sys/mman.h>

#if defined(__x86_64__)
#include <cpuid.h>
#endif

#ifndef PKEY_DISABLE_WRITE
#define PKEY_DISABLE_WRITE 0x2
#endif

#if defined(__x86_64__) && defined(__GLIBC__) &&                               \
    (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 27))
#define RBIPC_HAS_GLIBC_PKEY 1
#else
#define RBIPC_HAS_GLIBC_PKEY 0
#endif

/**
 * @brief Checks if host CPU and OS kernel support Intel Memory Protection Keys
 * (MPK/PKU).
 */
bool rbipc_mpk_available(void) {
#if RBIPC_HAS_GLIBC_PKEY
    /*
     * Cached capability probe. _Atomic since rbipc_mpk_available() may be
     * invoked concurrently by multiple threads; the idempotent write (1 or 0)
     * converges so relaxed ordering is sufficient.
     */
    static RBIPC_ATOMIC(int) cached = -1;
    const int cd = atomic_load_explicit(&cached, memory_order_relaxed);
    if (cd != -1) {
        return cd == 1;
    }

    unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
    bool supported = false;
    if (__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) {
        /* ECX bit 3: PKU (Protection Keys User pages) */
        /* ECX bit 4: OSPKE (OS has enabled CR4.PKE) */
        if ((ecx & RBIPC_CPUID_ECX_PKU_BIT) &&
            (ecx & RBIPC_CPUID_ECX_OSPKE_BIT)) {
            /* Verify kernel runtime support via pkey_alloc */
            int pkey = pkey_alloc(0, 0);
            if (pkey >= 0) {
                pkey_free(pkey);
                supported = true;
            } else if (errno == ENOSPC) {
                /* Kernel supports PKU, all 15 user keys are currently in use;
                 * do not permanently cache false. */
                atomic_store_explicit(&cached, 1, memory_order_relaxed);
                return true;
            }
        }
    }

    atomic_store_explicit(&cached, supported ? 1 : 0, memory_order_relaxed);
    return supported;
#else
    return false;
#endif
}

/**
 * @brief Initializes hardware MPK domain protection for an isolated ring.
 */
int rbipc_mpk_init(rbipc_ring_t *ring) {
    if (RBIPC_UNLIKELY(!ring)) {
        return RBIPC_ERR_INVAL;
    }

    ring->data_pkey = -1;

#if RBIPC_HAS_GLIBC_PKEY
    if (rbipc_mpk_available()) {
        /* Allocate data key: write-disabled by default */
        int data_key = pkey_alloc(0, PKEY_DISABLE_WRITE);
        if (data_key >= 0) {
            int rc = pkey_mprotect(ring->data_map, ring->data_size,
                                   PROT_READ | PROT_WRITE, data_key);
            if (rc == 0) {
                ring->data_pkey = data_key;
            } else {
                pkey_free(data_key);
            }
        }
    }
#endif

    /* Fail closed (M-q): the caller explicitly requested RBIPC_FLAG_ISOLATED.
     * Silently proceeding without a protection key would advertise an
     * isolation guarantee the process does not actually have (every
     * RBIPC_MPK_WRITE_SCOPE degrades to a no-op). If the platform cannot
     * enforce isolation — no PKU hardware, musl without pkey support, key
     * exhaustion, or pkey_mprotect failure — the create/attach fails with
     * RBIPC_ERR_NOTSUP and the caller decides. */
    if (RBIPC_UNLIKELY(ring->data_pkey < 0)) {
        rbipc_mpk_destroy(ring);
        return RBIPC_ERR_NOTSUP;
    }

    /*
     * Permanently seal virtual memory mappings (Linux 6.10+ mseal).
     *
     * mseal(2) is irreversible — it prevents later munmap()/mprotect() on the
     * sealed VMAs. To avoid a per-detach virtual address leak and a silent
     * munmap() failure on teardown, we record the fact that the regions were
     * actually sealed in ring->is_sealed. Teardown then deliberately skips the
     * impossible munmap(), releasing only the ring handle (and MPK keys); the
     * sealed address range remains reserved for the process lifetime by design.
     *
     * rbipc_vmem_seal() returns RBIPC_ERR_NOTSUP when mseal is unavailable, so
     * is_sealed is only raised when the kernel actually supports and applied
     * the seal. This keeps teardown munmap() working for the unsealed
     * (no-mseal) case and avoids leaking real VMAs.
     */
    ring->is_sealed = false;
    if (ring->ctrl_map && ring->ctrl_map_size > 0 && ring->data_map &&
        ring->data_size > 0) {
        int seal_ctrl = rbipc_vmem_seal(ring->ctrl_map, ring->ctrl_map_size);
        if (seal_ctrl == RBIPC_OK) {
            int seal_data = rbipc_vmem_seal(ring->data_map, ring->data_size);
            if (RBIPC_UNLIKELY(seal_data != RBIPC_OK)) {
                ring->is_sealed = true;
                rbipc_mpk_destroy(ring);
                return seal_data;
            }
            ring->is_sealed = true;
        } else if (RBIPC_UNLIKELY(seal_ctrl != RBIPC_ERR_NOTSUP)) {
            rbipc_mpk_destroy(ring);
            return seal_ctrl;
        }
    }

    return RBIPC_OK;
}

/**
 * @brief Releases a hardware protection key allocated by this process handle.
 * @details Protection keys from pkey_alloc() are strictly process-local (max
 *          15 user keys per process on x86-64), so both creators and attachers
 *          must release their key on detach. Resets *pkey to -1 to prevent
 *          double-free.
 */
RBIPC_INLINE void rbipc_mpk_free_key(int *pkey) {
#if RBIPC_HAS_GLIBC_PKEY
    if (*pkey > 0) {
        pkey_free(*pkey);
        *pkey = -1;
    }
#else
    *pkey = -1;
#endif
}

/**
 * @brief Releases hardware protection keys allocated for an isolated ring.
 */
void rbipc_mpk_destroy(rbipc_ring_t *ring) {
    if (!ring) {
        return;
    }
    /* When mseal(2) sealed the VMA, the mapping remains live for the process
     * lifetime with ring->data_pkey in its PTEs; freeing the key would allow
     * pkey_alloc() to alias it to a future ring and break domain isolation. */
    if (ring->is_sealed) {
        ring->data_pkey = -1;
        return;
    }
    rbipc_mpk_free_key(&ring->data_pkey);
}

/*
 * Per-thread PKRU nesting state for all 16 x86-64 protection keys.
 * Tracking depth and original write-disable state per key ensures nested or
 * interleaved write windows across multiple isolated rings never clobber each
 * other's protection bits, and always restore the enclosing thread's exact
 * write-disable bit when the outermost window closes.
 */
#define RBIPC_MPK_MAX_KEYS 16U
static RBIPC_THREAD_LOCAL uint32_t s_mpk_key_depth[RBIPC_MPK_MAX_KEYS] =
    RBIPC_ZERO_INIT;
static RBIPC_THREAD_LOCAL uint32_t s_mpk_saved_wd_mask = 0U;

/**
 * @brief Ensures read access to the data ring is enabled in the calling
 *        thread's PKRU register while keeping write-disable intact.
 */
void rbipc_mpk_allow_read(const rbipc_ring_t *ring) {
    if (!ring || ring->data_pkey <= 0 ||
        (uint32_t)ring->data_pkey >= RBIPC_MPK_MAX_KEYS) {
        return;
    }

    uint32_t k = (uint32_t)ring->data_pkey;
    uint32_t cur = rbipc_rdpkru();
    if (RBIPC_UNLIKELY((cur & RBIPC_PKRU_ACCESS_BIT(k)) != 0U)) {
        rbipc_wrpkru(cur & ~RBIPC_PKRU_ACCESS_BIT(k));
    }
}

/**
 * @brief Temporarily enables write permissions to the data ring via WRPKRU.
 */
void rbipc_mpk_allow_write(const rbipc_ring_t *ring) {
    if (!ring || ring->data_pkey <= 0 ||
        (uint32_t)ring->data_pkey >= RBIPC_MPK_MAX_KEYS) {
        return;
    }

    uint32_t k = (uint32_t)ring->data_pkey;
    uint32_t cur = rbipc_rdpkru();
    if (s_mpk_key_depth[k] == 0U) {
        if ((cur & RBIPC_PKRU_WRITE_BIT(k)) != 0U) {
            s_mpk_saved_wd_mask |= (1U << k);
        } else {
            s_mpk_saved_wd_mask &= ~(1U << k);
        }
    }
    s_mpk_key_depth[k]++;
    /* Clear both AD and WD bits so threads other than the allocating thread
     * (whose PKRU defaults to AD=1, WD=1 for new keys on Linux) can write. */
    rbipc_wrpkru(cur & ~(RBIPC_PKRU_ACCESS_BIT(k) | RBIPC_PKRU_WRITE_BIT(k)));
}

/**
 * @brief Disables write permissions to the data ring via WRPKRU.
 */
void rbipc_mpk_deny_write(const rbipc_ring_t *ring) {
    if (!ring || ring->data_pkey <= 0 ||
        (uint32_t)ring->data_pkey >= RBIPC_MPK_MAX_KEYS) {
        return;
    }

    uint32_t k = (uint32_t)ring->data_pkey;
    if (RBIPC_LIKELY(s_mpk_key_depth[k] > 0U)) {
        s_mpk_key_depth[k]--;
        if (s_mpk_key_depth[k] == 0U &&
            ((s_mpk_saved_wd_mask & (1U << k)) != 0U)) {
            uint32_t cur = rbipc_rdpkru();
            rbipc_wrpkru(cur | RBIPC_PKRU_WRITE_BIT(k));
        }
    }
}
