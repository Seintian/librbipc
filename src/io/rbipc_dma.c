/**
 * @file rbipc_dma.c
 * @brief Implementation of hardware-assisted asynchronous DMA offload engine
 * (Intel DSA).
 *
 * @details Probes Intel DSA capabilities, dispatches descriptors via
 * ENQCMD/MOVDIR64B for large payloads (>= 16 KiB), and falls back seamlessly to
 * AVX-512/AVX2 non-temporal streaming stores on systems without DSA hardware.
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
#include "rbipc_dma.h"
#include "rbipc_stream.h"
#include "rbipc_arch.h"
#include "rbipc_sync.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__x86_64__)
#include <cpuid.h>
#endif

/**
 * @brief Checks if host hardware supports Intel Data Streaming Accelerator
 * (DSA).
 * @details Cached capability probe. _Atomic since rbipc_dma_available() may be
 *          invoked concurrently by multiple threads; the idempotent write (1 or
 * 0) converges so relaxed ordering is sufficient.
 */
bool rbipc_dma_available(void) {
#if defined(__x86_64__)
    static RBIPC_ATOMIC(int) cached = -1;
    const int cd = atomic_load_explicit(&cached, memory_order_relaxed);
    if (cd != -1) {
        return cd == 1;
    }

    unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
    int supported = 0;
    if (__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) {
        /* ECX bit 27: MOVDIR64B, ECX bit 29: ENQCMD */
        if ((ecx & RBIPC_CPUID_ECX_MOVDIR64B_BIT) &&
            (ecx & RBIPC_CPUID_ECX_ENQCMD_BIT)) {
            /* Verify that /dev/dsa work queues exist */
            if (access(RBIPC_DSA_DEV_DIR, F_OK) == 0) {
                supported = 1;
            }
        }
    }

    atomic_store_explicit(&cached, supported, memory_order_relaxed);
    return supported == 1;
#else
    return false;
#endif
}

/**
 * @brief Lazily-initialized DSA shared work-queue context.
 * @details Holds the open /dev/dsa work-queue descriptor, the mmap'd MMIO
 *          submission portal, and a per-context completion record. The context
 *          is initialized once on first use and cached; a failed probe leaves
 *          it permanently disabled so the streaming fallback is used.
 */
typedef struct rbipc_dsa_wq {
    int fd;       /**< Open /dev/dsa work-queue fd, or -1 */
    void *portal; /**< mmap'd WQ submission portal, or NULL */
} rbipc_dsa_wq_t;

static rbipc_dsa_wq_t g_dsa_wq = {.fd = -1, .portal = nullptr};
/* 0 = uninitialized, 1 = initializing, 2 = ready, -1 = failed */
static RBIPC_ATOMIC(int) g_dsa_wq_state = 0;

/**
 * @brief Initialize the DSA work-queue context.
 * @details Opens the first available /dev/dsa work queue and mmaps its MMIO
 *          submission portal. Returns 0 on success, non-zero on any failure
 *          (no device, open/mmap error).
 */
static int rbipc_dsa_wq_init(rbipc_dsa_wq_t *wq) {
    /* Enumerate /dev/dsa/wq* character devices exposed by the idxd driver and
     * open the first accessible shared work queue. */
    DIR *dir = opendir(RBIPC_DSA_DEV_DIR);
    if (!dir) {
        return -1;
    }
    struct dirent *ent = nullptr;
    char wq_path[256];
    while ((ent = readdir(dir)) != nullptr) {
        if (strncmp(ent->d_name, "wq", 2) != 0) {
            continue;
        }
        int n = snprintf(wq_path, sizeof(wq_path), "%s/%s", RBIPC_DSA_DEV_DIR,
                         ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(wq_path)) {
            continue;
        }
        int fd = open(wq_path, O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        void *portal = mmap(nullptr, RBIPC_DSA_PORTAL_SIZE,
                            PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (portal != MAP_FAILED) {
            closedir(dir);
            wq->fd = fd;
            wq->portal = portal;
            return 0;
        }
        close(fd);
    }
    closedir(dir);
    return -1;
}

/**
 * @brief Get the lazily-initialized DSA work-queue context.
 * @return Pointer to the ready context, or NULL if DSA is unavailable/failed.
 */
static rbipc_dsa_wq_t *rbipc_dsa_wq_get(void) {
    const int state =
        atomic_load_explicit(&g_dsa_wq_state, memory_order_acquire);
    if (RBIPC_LIKELY(state == 2)) {
        return &g_dsa_wq;
    }
    if (state == -1) {
        return nullptr;
    }

    /* First caller claims initialization (0 -> 1); publishes 2 (ready) or -1
     * (failed) only after g_dsa_wq is fully initialized. */
    int expected = 0;
    if (atomic_compare_exchange_strong_explicit(&g_dsa_wq_state, &expected, 1,
                                                memory_order_acq_rel,
                                                memory_order_acquire)) {
        if (rbipc_dsa_wq_init(&g_dsa_wq) != 0) {
            atomic_store_explicit(&g_dsa_wq_state, -1, memory_order_release);
            return nullptr;
        }
        atomic_store_explicit(&g_dsa_wq_state, 2, memory_order_release);
        return &g_dsa_wq;
    }

    /* Another thread is initializing; wait until it publishes 2 or -1. */
    int result;
    while ((result = atomic_load_explicit(&g_dsa_wq_state,
                                          memory_order_acquire)) == 1) {
        rbipc_cpu_pause();
    }
    return (result == 2) ? &g_dsa_wq : nullptr;
}

/**
 * @brief Build a DSA MEMMOVE descriptor and dispatch it via ENQCMD.
 * @details Uses a stack-local 32-byte aligned completion record so concurrent
 *          threads never race on shared completion state.
 */
static int rbipc_dma_dispatch(rbipc_dsa_wq_t *wq, void *dst, const void *src,
                              size_t len) {
    rbipc_dma_completion_t comp = RBIPC_ZERO_INIT;
    atomic_init(&comp.status, 0U);

    rbipc_dma_desc_t desc;
    memset(&desc, 0, sizeof(desc));

    /* MEMMOVE opcode with CRAV (Completion Record Address Valid), RCR (Request
     * Completion Record), and CC (Cache Control — steer destination to LLC). */
    desc.flags_lo = (uint16_t)(RBIPC_DSA_FLAG_CRAV | RBIPC_DSA_FLAG_RCR |
                               RBIPC_DSA_FLAG_CC);
    desc.op = RBIPC_DSA_OP_MEMMOVE;
    desc.completion_addr = (uint64_t)(uintptr_t)&comp;
    desc.src_addr = (uint64_t)(uintptr_t)src;
    desc.dst_addr = (uint64_t)(uintptr_t)dst;
    desc.xfer_size = (uint32_t)len;

    if (rbipc_dma_enqcmd(wq->portal, &desc) != 0) {
        return -1; /* SWQ full; caller falls back to streaming */
    }

    /* Wait until hardware reports completion status (non-zero). The completion
     * record resides on the stack, so we must not return while hardware holds
     * its address. */
    uint8_t status = 0U;
    while ((status = atomic_load_explicit(&comp.status,
                                          memory_order_acquire)) == 0U) {
        rbipc_cpu_pause();
    }

    return (status == RBIPC_DMA_COMPLETION_STATUS_SUCCESS) ? 0 : -1;
}

/**
 * @brief Reserve a slot, copy the payload via Intel DSA (or streaming
 *        fallback), and commit the write.
 */
static int rbipc_dma_reserve_copy_commit(rbipc_ring_t *ring, const void *buf,
                                         size_t len, uint64_t timeout_ns) {
    void *slot_buf = nullptr;
    uint64_t ticket = 0;
    int rc = rbipc_reserve_write_timeout(ring, (uint32_t)len, timeout_ns,
                                         &slot_buf, &ticket);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        return rc;
    }

    /* Attempt hardware DMA dispatch when DSA is available; fall back to the
     * streaming pipeline on any failure (no WQ, SWQ full, completion error). */
    rbipc_dsa_wq_t *wq = rbipc_dsa_wq_get();
    if (RBIPC_LIKELY(wq != nullptr)) {
        if (rbipc_dma_dispatch(wq, slot_buf, buf, len) == 0) {
            return rbipc_commit_write(ring, ticket, (uint32_t)len);
        }
    }
    rbipc_stream_copy_auto(slot_buf, buf, len);
    return rbipc_commit_write(ring, ticket, (uint32_t)len);
}

/**
 * @brief Performs asynchronous hardware DMA payload write via Intel DSA (or
 * streaming fallback).
 */
int rbipc_write_dma(rbipc_ring_t *ring, const void *buf, size_t len) {
    if (RBIPC_UNLIKELY(!ring || !buf || len == 0 || len > UINT32_MAX)) {
        return RBIPC_ERR_INVAL;
    }

    /* When DSA is unavailable or payload is small, dispatch to vector streaming
     * pipeline */
    if (!rbipc_dma_available() || len < RBIPC_DMA_OFFLOAD_THRESHOLD) {
        uint64_t stream_ticket = 0;
        return rbipc_write_stream(ring, buf, (uint32_t)len, &stream_ticket);
    }

    return rbipc_dma_reserve_copy_commit(ring, buf, len, UINT64_MAX);
}

/**
 * @brief Performs non-blocking asynchronous hardware DMA payload write.
 */
int rbipc_write_dma_nonblock(rbipc_ring_t *ring, const void *buf, size_t len) {
    return rbipc_write_dma_timeout(ring, buf, len, 0);
}

/**
 * @brief Performs bounded-timeout asynchronous hardware DMA payload write.
 */
int rbipc_write_dma_timeout(rbipc_ring_t *ring, const void *buf, size_t len,
                            uint64_t timeout_ns) {
    if (RBIPC_UNLIKELY(!ring || !buf || len == 0 || len > UINT32_MAX)) {
        return RBIPC_ERR_INVAL;
    }

    if (!rbipc_dma_available() || len < RBIPC_DMA_OFFLOAD_THRESHOLD) {
        uint64_t stream_ticket = 0;
        return rbipc_write_stream_timeout(ring, buf, (uint32_t)len, timeout_ns,
                                          &stream_ticket);
    }

    return rbipc_dma_reserve_copy_commit(ring, buf, len, timeout_ns);
}
