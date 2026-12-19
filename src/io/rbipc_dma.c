/**
 * @file rbipc_dma.c
 * @brief Implementation of hardware-assisted asynchronous DMA offload engine
 * (Intel DSA).
 *
 * @details Probes Intel DSA capabilities, dispatches descriptors via
 * MOVDIR64B for large payloads (>= 16 KiB), and falls back seamlessly to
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
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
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
        /* ECX bit 27: MOVDIR64B — the only user-space submission instruction
         * usable without an SVA-bound PASID (ENQCMD would raise a
         * general-protection fault with PASID 0; see the BUG-2 note on
         * rbipc_dma_movdir64b). */
        if (ecx & RBIPC_CPUID_ECX_MOVDIR64B_BIT) {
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
 * @details Opens the first accessible **dedicated** /dev/dsa work queue and
 *          mmaps its MMIO submission portal. Shared work queues (SWQ) are
 *          skipped honestly: ENQCMD submission to a SWQ requires the process
 *          to hold an SVA-bound PASID (auto-filled from MSR_IA32_PASID, set
 *          only for SVA-bound processes), which user space cannot obtain
 *          without an iommu_sva bind — submitting with PASID 0 raises a
 * general-protection fault. Dedicated work queues accept PASID-less MOVDIR64B
 * submissions. Returns 0 on success, non-zero on any failure (no device, no
 *          dedicated queue, open/mmap error).
 */
static int rbipc_dsa_wq_init(rbipc_dsa_wq_t *wq) {
    /* Enumerate /dev/dsa/wq* character devices exposed by the idxd driver and
     * open the first accessible dedicated work queue. */
    DIR *dir = opendir(RBIPC_DSA_DEV_DIR);
    if (!dir) {
        return -1;
    }
    struct dirent *ent = nullptr;
    char wq_path[256];
    char mode_path[320];
    char mode_buf[32];
    while ((ent = readdir(dir)) != nullptr) {
        if (strncmp(ent->d_name, "wq", 2) != 0) {
            continue;
        }
        int n = snprintf(wq_path, sizeof(wq_path), "%s/%s", RBIPC_DSA_DEV_DIR,
                         ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(wq_path)) {
            continue;
        }
        /* Submission compatibility check: the WQ must be dedicated. The cdev
         * name maps 1:1 to its sysfs device, which exposes the configured
         * mode. An unreadable/unknown mode is skipped (cannot verify that
         * PASID-less MOVDIR64B submission is accepted). */
        int m = snprintf(mode_path, sizeof(mode_path),
                         "/sys/bus/dsa/devices/%s/mode", ent->d_name);
        if (m <= 0 || (size_t)m >= sizeof(mode_path)) {
            continue;
        }
        int mfd = open(mode_path, O_RDONLY | O_CLOEXEC);
        if (mfd < 0) {
            continue;
        }
        ssize_t got = read(mfd, mode_buf, sizeof(mode_buf) - 1);
        close(mfd);
        if (got <= 0) {
            continue;
        }
        mode_buf[got] = '\0';
        if (strncmp(mode_buf, "dedicated", strlen("dedicated")) != 0) {
            continue; /* shared WQ: ENQCMD + SVA PASID required — skipped */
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
 * @brief Orphaned completion record parked after a bounded-dispatch timeout.
 * @details A bounded dispatch that times out must return while the device may
 *          still be writing its completion record. The record therefore lives
 *          on the heap and is parked on this list; it is only freed by a later
 *          dispatch once hardware has written a non-zero status (the record is
 *          never freed while status == 0). The payload destination slot stays
 *          reserved (never committed), so the ring does not recycle it while
 *          the transfer is in flight.
 */
typedef struct rbipc_dma_orphan {
    alignas(32) rbipc_dma_completion_t comp; /**< 32-byte aligned record. */
    struct rbipc_dma_orphan *next;           /**< Park list link. */
} rbipc_dma_orphan_t;

static pthread_mutex_t g_dsa_orphan_lock = PTHREAD_MUTEX_INITIALIZER;
static rbipc_dma_orphan_t *g_dsa_orphans = nullptr;

/**
 * @brief Free every parked completion record whose device write has landed.
 * @details Called before each dispatch. Records with status == 0 stay parked:
 *          hardware may still hold their address.
 */
static void rbipc_dma_orphan_drain(void) {
    rbipc_dma_orphan_t *reap = nullptr;
    pthread_mutex_lock(&g_dsa_orphan_lock);
    rbipc_dma_orphan_t **pp = &g_dsa_orphans;
    while (*pp != nullptr) {
        rbipc_dma_orphan_t *orphan = *pp;
        if (atomic_load_explicit(&orphan->comp.status, memory_order_acquire) !=
            0U) {
            *pp = orphan->next;
            orphan->next = reap;
            reap = orphan;
        } else {
            pp = &orphan->next;
        }
    }
    pthread_mutex_unlock(&g_dsa_orphan_lock);
    while (reap != nullptr) {
        rbipc_dma_orphan_t *orphan = reap;
        reap = orphan->next;
        free(orphan);
    }
}

/** Dispatch outcomes for `rbipc_dma_dispatch`. */
#define RBIPC_DMA_DISPATCH_OK 0 /**< Transfer completed successfully. */
#define RBIPC_DMA_DISPATCH_SUBMIT_FAIL                                         \
    (-1) /**< Submission failed / HW error. */
#define RBIPC_DMA_DISPATCH_TIMEOUT                                             \
    1 /**< Deadline expired before completion.                                 \
       */

/**
 * @brief Build a DSA MEMMOVE descriptor and dispatch it via MOVDIR64B.
 * @details The completion record is stack-local for unbounded waits (no other
 *          thread can observe the address, and we never return early) and
 *          heap-allocated for bounded waits, where a timeout parks the record
 *          on the orphan list instead of leaving hardware writing into dead
 *          stack memory.
 *
 * @param[in] wq          Ready work-queue context.
 * @param[in] dst         Destination (ring slot payload).
 * @param[in] src         Source payload buffer.
 * @param[in] len         Payload byte count.
 * @param[in] deadline_ns Absolute monotonic deadline for the completion poll,
 *                        or UINT64_MAX for an unbounded wait.
 *
 * @return RBIPC_DMA_DISPATCH_OK on success,
 *         RBIPC_DMA_DISPATCH_SUBMIT_FAIL when submission fails or hardware
 *         reports a completion error (caller falls back to CPU streaming),
 *         RBIPC_DMA_DISPATCH_TIMEOUT when the deadline expired (caller must
 *         NOT touch the destination: the transfer may still be in flight).
 */
static int rbipc_dma_dispatch(rbipc_dsa_wq_t *wq, void *dst, const void *src,
                              size_t len, uint64_t deadline_ns) {
    bool bounded = (deadline_ns != UINT64_MAX);
    rbipc_dma_completion_t stack_comp;
    rbipc_dma_orphan_t *heap = nullptr;
    rbipc_dma_completion_t *comp;

    if (bounded) {
        rbipc_dma_orphan_drain();
        heap = (rbipc_dma_orphan_t *)aligned_alloc(alignof(rbipc_dma_orphan_t),
                                                   sizeof(rbipc_dma_orphan_t));
        if (RBIPC_UNLIKELY(heap == nullptr)) {
            return RBIPC_DMA_DISPATCH_SUBMIT_FAIL; /* CPU streaming fallback */
        }
        atomic_init(&heap->comp.status, 0U);
        comp = &heap->comp;
    } else {
        stack_comp = (rbipc_dma_completion_t)RBIPC_ZERO_INIT;
        atomic_init(&stack_comp.status, 0U);
        comp = &stack_comp;
    }

    rbipc_dma_desc_t desc;
    memset(&desc, 0, sizeof(desc));

    /* MEMMOVE opcode with CRAV (Completion Record Address Valid), RCR (Request
     * Completion Record), and CC (Cache Control — steer destination to LLC). */
    desc.flags_lo = (uint16_t)(RBIPC_DSA_FLAG_CRAV | RBIPC_DSA_FLAG_RCR |
                               RBIPC_DSA_FLAG_CC);
    desc.op = RBIPC_DSA_OP_MEMMOVE;
    desc.completion_addr = (uint64_t)(uintptr_t)comp;
    desc.src_addr = (uint64_t)(uintptr_t)src;
    desc.dst_addr = (uint64_t)(uintptr_t)dst;
    desc.xfer_size = (uint32_t)len;

    rbipc_dma_movdir64b(wq->portal, &desc);

    /* Wait until hardware reports completion status (non-zero). The completion
     * record must not be released while hardware holds its address: unbounded
     * waits spin on the stack record forever; bounded waits park the heap
     * record on the orphan list at the deadline and report the timeout. */
    while (atomic_load_explicit(&comp->status, memory_order_acquire) == 0U) {
        if (RBIPC_UNLIKELY(bounded &&
                           rbipc_clock_monotonic_ns() >= deadline_ns)) {
            pthread_mutex_lock(&g_dsa_orphan_lock);
            heap->next = g_dsa_orphans;
            g_dsa_orphans = heap;
            pthread_mutex_unlock(&g_dsa_orphan_lock);
            return RBIPC_DMA_DISPATCH_TIMEOUT;
        }
        rbipc_cpu_pause();
    }

    int rc = (atomic_load_explicit(&comp->status, memory_order_acquire) ==
              RBIPC_DMA_COMPLETION_STATUS_SUCCESS)
                 ? RBIPC_DMA_DISPATCH_OK
                 : RBIPC_DMA_DISPATCH_SUBMIT_FAIL;
    free(heap); /* stack record: freeing nullptr is a no-op */
    return rc;
}

/**
 * @brief Reserve a slot, copy the payload via Intel DSA (or streaming
 *        fallback), and commit the write.
 * @details The caller's deadline bounds the ring-reservation wait *and* the
 *          device completion poll (BUG-12). On a dispatch timeout the turn is
 *          deliberately left reserved — never committed and never CPU-copied
 *          over, because the in-flight transfer may still be writing the slot
 *          buffer; the fail-closed outcome is @ref RBIPC_ERR_TIMEOUT with the
 *          slot recovering via the audit engine when the process exits.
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

    /* Absolute deadline for the device completion poll. timeout_ns == 0
     * (non-blocking reserve) does not bound the device wait — the copy must
     * complete before commit; timeout_ns == UINT64_MAX stays unbounded. */
    uint64_t deadline_ns = UINT64_MAX;
    if (timeout_ns != 0 && timeout_ns != UINT64_MAX) {
        uint64_t now = rbipc_clock_monotonic_ns();
        deadline_ns =
            (timeout_ns >= UINT64_MAX - now) ? UINT64_MAX : now + timeout_ns;
    }

    /* Attempt hardware DMA dispatch when DSA is available; fall back to the
     * streaming pipeline on submission failure or completion error (no WQ,
     * WQ full, allocation failure, completion error). */
    rbipc_dsa_wq_t *wq = rbipc_dsa_wq_get();
    if (RBIPC_LIKELY(wq != nullptr)) {
        int drc = rbipc_dma_dispatch(wq, slot_buf, buf, len, deadline_ns);
        if (drc == RBIPC_DMA_DISPATCH_OK) {
            return rbipc_commit_write(ring, ticket, (uint32_t)len);
        }
        if (drc == RBIPC_DMA_DISPATCH_TIMEOUT) {
            /* Leave the turn reserved (fail-closed): the slot buffer must not
             * be recycled or CPU-written while the transfer is in flight. */
            return RBIPC_ERR_TIMEOUT;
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
