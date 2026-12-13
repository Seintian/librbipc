/**
 * @file rbipc_futex.c
 * @brief Implementation of Linux sys_futex kernel syscall wrappers.
 * @details Implements timespec duration decomposition, process-shared futex
 * wait suspension, and waiter wakeup dispatching.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc.h"
#include "rbipc_futex.h"
#include "rbipc_attr.h"
#include "rbipc_math.h"
#include "rbipc_predicate.h"

#include <unistd.h>
#include <errno.h>
#include <sys/syscall.h>
#include <linux/futex.h>

/**
 * @brief Splits nanoseconds into seconds and remaining nanoseconds.
 *
 * @details Microarchitectural Optimization: Reciprocal Constant Multiplication.
 * Division and modulo by the constant `1000000000ULL` are transformed by the
 * optimizing backend into an integer multiplication by reciprocal
 * `0x89705F4136B4A598ULL` and a right shift. The remainder is calculated via
 * `ns - (sec * 1000000000ULL)`, entirely eliminating the 40-80 cycle hardware
 * `div` instruction from timer and timeout setup paths.
 */
#define RBIPC_TIME_T_MAX                                                       \
    ((sizeof(time_t) >= 8U) ? (uint64_t)INT64_MAX : (uint64_t)INT32_MAX)

RBIPC_LEAF
void rbipc_ns_to_timespec(uint64_t ns, struct timespec *RBIPC_RESTRICT ts) {
    if (RBIPC_UNLIKELY(rbipc_is_null(ts))) {
        return;
    }
    uint64_t sec = ns / RBIPC_NSEC_PER_SEC;
    if (sec > RBIPC_TIME_T_MAX) {
        ts->tv_sec = (time_t)RBIPC_TIME_T_MAX;
        ts->tv_nsec = (long)(RBIPC_NSEC_PER_SEC - 1ULL);
        return;
    }
    ts->tv_sec = (time_t)sec;
    ts->tv_nsec = (long)(ns - (sec * RBIPC_NSEC_PER_SEC));
}

/**
 * @brief Suspends current thread via FUTEX_WAIT on process-shared memory
 * address.
 */
RBIPC_LEAF
int rbipc_futex_wait(_Atomic uint32_t *uaddr, uint32_t val,
                     const struct timespec *RBIPC_RESTRICT timeout) {
    if (RBIPC_UNLIKELY(rbipc_is_null(uaddr))) {
        return -EINVAL;
    }
    /* Process-shared futex wait (FUTEX_WAIT without FUTEX_PRIVATE_FLAG) */
    long ret = syscall(SYS_futex, (uint32_t *)uaddr, FUTEX_WAIT, val, timeout,
                       NULL, 0);
    if (ret != 0) {
        return -errno;
    }
    return 0;
}

/**
 * @brief Wakes up to @p count waiters on process-shared futex address.
 */
RBIPC_LEAF
int rbipc_futex_wake(_Atomic uint32_t *uaddr, int count) {
    if (RBIPC_UNLIKELY(rbipc_is_null(uaddr))) {
        return -EINVAL;
    }
    long ret =
        syscall(SYS_futex, (uint32_t *)uaddr, FUTEX_WAKE, count, NULL, NULL, 0);
    if (ret < 0) {
        return -errno;
    }
    return (int)ret;
}

static inline const uint32_t *rbipc_futex_low32_addr(
    const _Atomic uint64_t *slot_seq) {
    const char *base = (const char *)slot_seq;
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
    return (const uint32_t *)(base + RBIPC_U64_LOW32_OFFSET);
#else
    return (const uint32_t *)base;
#endif
}

RBIPC_LEAF
int rbipc_futex_wake_slot(const _Atomic uint64_t *slot_seq, int count) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slot_seq))) {
        return -EINVAL;
    }
    const uint32_t *low_uaddr = rbipc_futex_low32_addr(slot_seq);
    long ret = syscall(SYS_futex, (const uint32_t *)low_uaddr, FUTEX_WAKE,
                       count, NULL, NULL, 0);
    if (ret < 0) {
        return -errno;
    }
    return (int)ret;
}

RBIPC_LEAF
bool rbipc_futex_has_waitv(void) {
#if defined(__linux__) && defined(SYS_futex_waitv)
    static _Atomic int s_has_waitv = -1;
    int cached = atomic_load_explicit(&s_has_waitv, memory_order_acquire);
    if (RBIPC_LIKELY(cached != -1)) {
        return cached == 1;
    }
    uint32_t dummy = 0;
    struct futex_waitv probe = {
        .val = 1,
        .uaddr = (uintptr_t)&dummy,
        .flags = FUTEX2_SIZE_U32,
        .__reserved = 0,
    };
    long ret = syscall(SYS_futex_waitv, &probe, 1, 0, NULL, CLOCK_MONOTONIC);
    /* Treat seccomp EPERM/ENOSYS/EINVAL as unsupported so containers fall back
     * cleanly to legacy SYS_futex. */
    int res =
        (ret == 0 || (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)))
            ? 1
            : 0;
    atomic_store_explicit(&s_has_waitv, res, memory_order_release);
    return res == 1;
#else
    return false;
#endif
}

RBIPC_LEAF
bool rbipc_futex2_has_u64(void) {
#if defined(__linux__) && defined(SYS_futex_waitv)
    static _Atomic int s_has_u64 = -1;
    int cached = atomic_load_explicit(&s_has_u64, memory_order_acquire);
    if (RBIPC_LIKELY(cached != -1)) {
        return cached == 1;
    }
    if (!rbipc_futex_has_waitv()) {
        atomic_store_explicit(&s_has_u64, 0, memory_order_release);
        return false;
    }
    uint64_t dummy = 0;
    struct futex_waitv w = {
        .val = 1,
        .uaddr = (uintptr_t)&dummy,
        .flags = FUTEX2_SIZE_U64,
        .__reserved = 0,
    };
    long ret = syscall(SYS_futex_waitv, &w, 1, 0, NULL, CLOCK_MONOTONIC);
    /*
     * A working 64-bit futex_waitv returns -1 with errno == EAGAIN (or
     * EWOULDBLOCK) because dummy(0) != w.val(1), or 0 if woken. Any other
     * negative error (e.g. EINVAL for unsupported FUTEX2_SIZE_U64) means u64
     * is unsupported and we fall back to u32.
     */
    int res =
        (ret == 0 || (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)))
            ? 1
            : 0;
    atomic_store_explicit(&s_has_u64, res, memory_order_release);
    return res == 1;
#else
    return false;
#endif
}

RBIPC_LEAF
int rbipc_futex_waitv(const struct futex_waitv *waiters,
                      unsigned int nr_waiters, uint64_t timeout_ns) {
#if defined(__linux__) && defined(SYS_futex_waitv)
    if (RBIPC_UNLIKELY(rbipc_is_null(waiters) || nr_waiters == 0 ||
                       nr_waiters > FUTEX_WAITV_MAX)) {
        return -EINVAL;
    }

    struct timespec ts;
    struct timespec *pts = NULL;
    if (timeout_ns != UINT64_MAX) {
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t sec_add = timeout_ns / RBIPC_NSEC_PER_SEC;
        uint64_t nsec_add = timeout_ns % RBIPC_NSEC_PER_SEC;
        uint64_t total_nsec = (uint64_t)ts.tv_nsec + nsec_add;
        uint64_t carry = total_nsec / RBIPC_NSEC_PER_SEC;
        long final_nsec = (long)(total_nsec % RBIPC_NSEC_PER_SEC);
        time_t final_sec = 0;
        if (RBIPC_UNLIKELY(sec_add > RBIPC_TIME_T_MAX - carry ||
                           RBIPC_CKD_ADD(&final_sec, ts.tv_sec,
                                         (time_t)(sec_add + carry)))) {
            ts.tv_sec = (time_t)RBIPC_TIME_T_MAX;
            ts.tv_nsec = (long)(RBIPC_NSEC_PER_SEC - 1ULL);
        } else {
            ts.tv_sec = final_sec;
            ts.tv_nsec = final_nsec;
        }
        pts = &ts;
    }

    long ret =
        syscall(SYS_futex_waitv, waiters, nr_waiters, 0, pts, CLOCK_MONOTONIC);
    if (ret < 0) {
        return -errno;
    }
    return (int)ret;
#else
    (void)waiters;
    (void)nr_waiters;
    (void)timeout_ns;
    return -ENOSYS;
#endif
}

/**
 * @brief Normalizes futex wait status codes to standard rbipc status codes.
 */
RBIPC_INLINE int rbipc_futex_normalize_wait_status(int rc) {
    if (rc >= 0 || rc == -EAGAIN || rc == -EWOULDBLOCK || rc == -EINTR) {
        return RBIPC_OK;
    }
    if (rc == -ETIMEDOUT) {
        return RBIPC_ERR_TIMEOUT;
    }
    /* Map raw Linux negative errnos to RBIPC_ERR_SYS (preserving errno) so
     * they never collide with RBIPC_ERR_* codes (e.g. -EINTR == -4 == FULL). */
    errno = -rc;
    return RBIPC_ERR_SYS;
}

RBIPC_LEAF
int rbipc_futex_wait_or_shutdown(_Atomic uint32_t *uaddr, uint32_t val,
                                 const _Atomic uint32_t *shutdown_flag,
                                 uint64_t timeout_ns) {
    if (RBIPC_UNLIKELY(rbipc_is_null(uaddr))) {
        return RBIPC_ERR_INVAL;
    }

    if (shutdown_flag && rbipc_futex_has_waitv()) {
        struct futex_waitv waiters[2];
        waiters[0].val = val;
        waiters[0].uaddr = (uintptr_t)uaddr;
        waiters[0].flags = FUTEX2_SIZE_U32;
        waiters[0].__reserved = 0;

        waiters[1].val = 0;
        waiters[1].uaddr = (uintptr_t)shutdown_flag;
        waiters[1].flags = FUTEX2_SIZE_U32;
        waiters[1].__reserved = 0;

        int rc = rbipc_futex_waitv(waiters, 2, timeout_ns);
        int status = rbipc_futex_normalize_wait_status(rc);
        if (rc != -ENOSYS) {
            return status;
        }
    }

    if (shutdown_flag &&
        atomic_load_explicit(shutdown_flag, memory_order_acquire) != 0) {
        return RBIPC_OK;
    }

    struct timespec ts;
    struct timespec *pts = NULL;
    if (timeout_ns != UINT64_MAX) {
        rbipc_ns_to_timespec(timeout_ns, &ts);
        pts = &ts;
    }
    int rc = rbipc_futex_wait(uaddr, val, pts);
    return rbipc_futex_normalize_wait_status(rc);
}

RBIPC_LEAF
int rbipc_futex2_wait_slot_or_proxy_or_shutdown(
    const _Atomic uint64_t *slot_seq, uint64_t expected_seq,
    _Atomic uint32_t *proxy_seq, const _Atomic uint32_t *shutdown_flag,
    uint64_t timeout_ns) {
    if (RBIPC_UNLIKELY(rbipc_is_null(slot_seq))) {
        return RBIPC_ERR_INVAL;
    }

    if (rbipc_futex_has_waitv()) {
        struct futex_waitv waiters[3];
        unsigned int nr = 0;

        /* Always wait on the low 32 bits with FUTEX2_SIZE_U32 so it matches
         * rbipc_futex_wake_slot()'s 32-bit SYS_futex(FUTEX_WAKE) hash bucket.
         */
        waiters[nr].val = (uint32_t)expected_seq;
        waiters[nr].uaddr = (uintptr_t)rbipc_futex_low32_addr(slot_seq);
        waiters[nr].flags = FUTEX2_SIZE_U32;
        waiters[nr].__reserved = 0;
        nr++;

        if (proxy_seq) {
            waiters[nr].val =
                atomic_load_explicit(proxy_seq, memory_order_relaxed);
            waiters[nr].uaddr = (uintptr_t)proxy_seq;
            waiters[nr].flags = FUTEX2_SIZE_U32;
            waiters[nr].__reserved = 0;
            nr++;
        }

        if (shutdown_flag) {
            waiters[nr].val = 0;
            waiters[nr].uaddr = (uintptr_t)shutdown_flag;
            waiters[nr].flags = FUTEX2_SIZE_U32;
            waiters[nr].__reserved = 0;
            nr++;
        }

        int rc = rbipc_futex_waitv(waiters, nr, timeout_ns);
        int status = rbipc_futex_normalize_wait_status(rc);
        if (rc != -ENOSYS) {
            return status;
        }
    }

    /* Fallback: snapshot proxy_seq BEFORE re-checking slot_seq so a wake
     * occurring between the slot_seq check and futex_wait cannot be lost. */
    uint32_t cur_proxy =
        proxy_seq ? atomic_load_explicit(proxy_seq, memory_order_acquire) : 0U;
    if (atomic_load_explicit(slot_seq, memory_order_acquire) != expected_seq) {
        return RBIPC_OK;
    }
    if (shutdown_flag &&
        atomic_load_explicit(shutdown_flag, memory_order_acquire) != 0) {
        return RBIPC_OK;
    }
    if (proxy_seq) {
        return rbipc_futex_wait_or_shutdown(proxy_seq, cur_proxy, shutdown_flag,
                                            timeout_ns);
    }

    if (shutdown_flag &&
        atomic_load_explicit(shutdown_flag, memory_order_acquire) != 0) {
        return RBIPC_OK;
    }

    struct timespec ts;
    struct timespec *pts = NULL;
    if (timeout_ns != UINT64_MAX) {
        rbipc_ns_to_timespec(timeout_ns, &ts);
        pts = &ts;
    }
    const uint32_t *low_uaddr = rbipc_futex_low32_addr(slot_seq);
    long ret = syscall(SYS_futex, (const uint32_t *)low_uaddr, FUTEX_WAIT,
                       (uint32_t)expected_seq, pts, NULL, 0);
    int rc = (ret != 0) ? -errno : 0;
    return rbipc_futex_normalize_wait_status(rc);
}

RBIPC_LEAF
int rbipc_futex2_wait_slot_or_shutdown(const _Atomic uint64_t *slot_seq,
                                       uint64_t expected_seq,
                                       const _Atomic uint32_t *shutdown_flag,
                                       uint64_t timeout_ns) {
    return rbipc_futex2_wait_slot_or_proxy_or_shutdown(
        slot_seq, expected_seq, NULL, shutdown_flag, timeout_ns);
}

RBIPC_LEAF
int rbipc_futex_wake_op(_Atomic uint32_t *uaddr1, int val1,
                        _Atomic uint32_t *uaddr2, int val2, uint32_t op,
                        uint32_t oparg, uint32_t cmp, uint32_t cmparg) {
#if defined(__linux__) && defined(FUTEX_WAKE_OP)
    if (RBIPC_UNLIKELY(rbipc_is_null(uaddr1) || rbipc_is_null(uaddr2))) {
        return -EINVAL;
    }
    uint32_t val3 =
        (((op & RBIPC_FUTEX_OP_MASK) << RBIPC_FUTEX_OP_SHIFT) |
         ((cmp & RBIPC_FUTEX_OP_MASK) << RBIPC_FUTEX_CMP_SHIFT) |
         ((oparg & RBIPC_FUTEX_OPARG_MASK) << RBIPC_FUTEX_OPARG_SHIFT) |
         (cmparg & RBIPC_FUTEX_OPARG_MASK));
    long ret = syscall(SYS_futex, (uint32_t *)uaddr1, FUTEX_WAKE_OP, val1, val2,
                       (uint32_t *)uaddr2, val3);
    if (ret < 0) {
        return -errno;
    }
    return (int)ret;
#else
    (void)uaddr1;
    (void)val1;
    (void)uaddr2;
    (void)val2;
    (void)op;
    (void)oparg;
    (void)cmp;
    (void)cmparg;
    return -ENOSYS;
#endif
}
