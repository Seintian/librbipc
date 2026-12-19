/**
 * @file rbipc_reactor.c
 * @brief Implementation of asynchronous eventfd and epoll reactor notification
 * engine.
 *
 * @details Implements non-blocking eventfd creation, binding, notification
 * signaling, counter draining, and resource cleanup.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc_internal.h"
#include "rbipc_reactor.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

RBIPC_NODISCARD bool rbipc_fd_is_eventfd(int fd) {
    static const char kEventfdTarget[] = "anon_inode:[eventfd]";
    char path[32];
    char target[64];
    int n = snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    if (RBIPC_UNLIKELY(n < 0 || (size_t)n >= sizeof(path))) {
        return false;
    }
    ssize_t r = readlink(path, target, sizeof(target) - 1);
    if (RBIPC_UNLIKELY(r < 0)) {
        return false;
    }
    target[r] = '\0';
    return (size_t)r == sizeof(kEventfdTarget) - 1 &&
           memcmp(target, kEventfdTarget, sizeof(kEventfdTarget) - 1) == 0;
}

RBIPC_LEAF
int rbipc_reactor_enable(rbipc_ring_t *RBIPC_RESTRICT ring,
                         int *RBIPC_RESTRICT out_fd) {
    if (RBIPC_UNLIKELY(!ring || !out_fd)) {
        return RBIPC_ERR_INVAL;
    }
    int bound = atomic_load_explicit(&ring->event_fd, memory_order_relaxed);
    if (bound >= 0) {
        *out_fd = bound;
        return RBIPC_OK;
    }
    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (RBIPC_UNLIKELY(fd < 0)) {
        return RBIPC_ERR_SYS;
    }
    /* M-g: install with CAS so concurrent first-time enablers cannot leak
     * descriptors — the loser closes its own fd and reports the winner's.
     * (Enable racing disable on the same handle remains unsupported, as
     * before: handle configuration is single-threaded by contract.) */
    int expected = -1;
    if (!atomic_compare_exchange_strong_explicit(&ring->event_fd, &expected, fd,
                                                 memory_order_release,
                                                 memory_order_relaxed)) {
        close(fd);
        *out_fd = expected;
        return RBIPC_OK;
    }
    ring->owns_eventfd = true;
    ring->owns_eventfd = true;
    if (ring->hdr) {
        atomic_fetch_add_explicit(&ring->hdr->eventfd_waiters, 1,
                                  memory_order_release);
    }
    *out_fd = fd;
    return RBIPC_OK;
}

/**
 * @brief Release the current eventfd's waiter contribution and close it if
 * owned.
 * @details Decrements eventfd_waiters (if a header is present) and closes the
 *          descriptor only when this handle created it. Leaves ring->event_fd
 *          untouched so callers can assign the replacement value.
 */
static void rbipc_reactor_release_fd(rbipc_ring_t *ring) {
    int bound = atomic_load_explicit(&ring->event_fd, memory_order_relaxed);
    if (bound < 0) {
        return;
    }
    if (ring->hdr) {
        uint32_t prev = atomic_load_explicit(&ring->hdr->eventfd_waiters,
                                             memory_order_relaxed);
        while (prev > 0U) {
            if (atomic_compare_exchange_weak_explicit(
                    &ring->hdr->eventfd_waiters, &prev, prev - 1U,
                    memory_order_acq_rel, memory_order_relaxed)) {
                if (prev == 1U) {
                    atomic_store_explicit(&ring->hdr->eventfd_signaled, 0U,
                                          memory_order_release);
                    if (RBIPC_UNLIKELY(ring->is_cxl)) {
                        rbipc_clwb(&ring->hdr->eventfd_signaled);
                        rbipc_clwb_fence();
                    }
                }
                break;
            }
        }
    }
    if (ring->owns_eventfd) {
        close(bound);
    }
}

RBIPC_LEAF
int rbipc_reactor_set_fd(rbipc_ring_t *RBIPC_RESTRICT ring, int event_fd) {
    if (RBIPC_UNLIKELY(!ring || event_fd < 0)) {
        return RBIPC_ERR_INVAL;
    }
    /* Zero-trust type validation (BUG-10): the reactor's signal path writes
     * 8 bytes into this descriptor, so it must be a kernel eventfd object —
     * binding an arbitrary descriptor (e.g. a memfd holding shared memory)
     * would corrupt it on the first producer wakeup. */
    if (RBIPC_UNLIKELY(!rbipc_fd_is_eventfd(event_fd))) {
        return RBIPC_ERR_INVAL;
    }
    /*
     * If this handle already carries a counted eventfd, release its waiter
     * contribution before switching to the new one. This holds regardless of
     * ownership so that re-setting an externally supplied fd does not drift
     * eventfd_waiters upward by 1 per call (M13). Only close the descriptor if
     * this handle created it.
     */
    rbipc_reactor_release_fd(ring);
    atomic_store_explicit(&ring->event_fd, event_fd, memory_order_release);
    ring->owns_eventfd = false;
    if (ring->hdr) {
        atomic_fetch_add_explicit(&ring->hdr->eventfd_waiters, 1,
                                  memory_order_release);
    }
    return RBIPC_OK;
}

RBIPC_LEAF
int rbipc_reactor_get_fd(const rbipc_ring_t *RBIPC_RESTRICT ring,
                         int *RBIPC_RESTRICT out_fd) {
    if (RBIPC_UNLIKELY(!ring || !out_fd)) {
        return RBIPC_ERR_INVAL;
    }
    if (atomic_load_explicit(&ring->event_fd, memory_order_relaxed) < 0) {
        return RBIPC_ERR_NOTSUP;
    }
    *out_fd = atomic_load_explicit(&ring->event_fd, memory_order_relaxed);
    return RBIPC_OK;
}

RBIPC_LEAF
int rbipc_reactor_drain(const rbipc_ring_t *RBIPC_RESTRICT ring) {
    if (RBIPC_UNLIKELY(!ring)) {
        return RBIPC_ERR_INVAL;
    }
    if (atomic_load_explicit(&ring->event_fd, memory_order_relaxed) < 0) {
        return RBIPC_ERR_NOTSUP;
    }
    uint64_t val = 0;
    ssize_t n =
        read(atomic_load_explicit(&ring->event_fd, memory_order_relaxed), &val,
             sizeof(val));
    int rc = RBIPC_OK;
    if (n < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            rc = RBIPC_ERR_SYS;
        }
    } else if (n != (ssize_t)sizeof(val)) {
        rc = RBIPC_ERR_SYS;
    }
    /* Re-arm the dedicated ABI v3 NAPI edge-coalescing latch with seq_cst
     * ordering so any subsequent commit/release after draining emits a fresh
     * wakeup. */
    if (rc == RBIPC_OK && ring->hdr) {
        atomic_store_explicit(&ring->hdr->eventfd_signaled, 0U,
                              memory_order_seq_cst);
        if (RBIPC_UNLIKELY(ring->is_cxl)) {
            rbipc_clwb(&ring->hdr->eventfd_signaled);
            rbipc_clwb_fence();
        }
    }
    return rc;
}

RBIPC_LEAF
void rbipc_reactor_cleanup(rbipc_ring_t *ring) {
    if (!ring)
        return;
    rbipc_reactor_release_fd(ring);
    atomic_store_explicit(&ring->event_fd, -1, memory_order_release);
    ring->owns_eventfd = false;
}

/* ============================================================================
 * Public Eventfd API Wrappers
 * ============================================================================
 */

RBIPC_LEAF
int rbipc_enable_eventfd(rbipc_ring_t *RBIPC_RESTRICT ring,
                         int *RBIPC_RESTRICT out_fd) {
    return rbipc_reactor_enable(ring, out_fd);
}

RBIPC_LEAF
int rbipc_set_eventfd(rbipc_ring_t *RBIPC_RESTRICT ring, int event_fd) {
    return rbipc_reactor_set_fd(ring, event_fd);
}

RBIPC_LEAF
int rbipc_get_eventfd(const rbipc_ring_t *RBIPC_RESTRICT ring,
                      int *RBIPC_RESTRICT out_fd) {
    return rbipc_reactor_get_fd(ring, out_fd);
}

RBIPC_LEAF
int rbipc_eventfd_drain(const rbipc_ring_t *RBIPC_RESTRICT ring) {
    return rbipc_reactor_drain(ring);
}
