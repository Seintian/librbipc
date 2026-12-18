/**
 * @file test_unit_sync.c
 * @brief Unit tests for sync backoff, timeouts, and futex waking
 */

#include "rbipc.h"
#include "rbipc_sync.h"
#include "rbipc_futex.h"
#include <stdio.h>
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <time.h>

static void test_sync_state(void) {
    rbipc_sync_state_t state;
    rbipc_sync_state_init(&state, UINT64_MAX);
    assert(state.has_deadline == false);

    rbipc_sync_state_init(&state, RBIPC_NSEC_PER_MSEC); /* 1ms */
    assert(state.has_deadline == true);
    assert(state.deadline_ns > 0);

    /* NULL safety */
    rbipc_sync_state_init(nullptr, 0);
}

static void test_asymmetric_waiter_registration(void) {
    RBIPC_ATOMIC(uint32_t) waiters;
    atomic_init(&waiters, 0);

    rbipc_sync_register_waiter(&waiters);
    assert(atomic_load(&waiters) == 1);
    rbipc_sync_register_waiter(&waiters);
    assert(atomic_load(&waiters) == 2);

    rbipc_sync_deregister_waiter(&waiters);
    assert(atomic_load(&waiters) == 1);
    rbipc_sync_deregister_waiter(&waiters);
    assert(atomic_load(&waiters) == 0);

    /* Explicit asymmetric barrier invocation */
    rbipc_sync_asymmetric_barrier();

    /* Test wait registered timeout */
    RBIPC_ATOMIC(uint32_t) futex_word;
    atomic_init(&futex_word, 0);
    rbipc_sync_state_t state;
    rbipc_sync_state_init(&state, 1); /* 1ns timeout */

    rbipc_sync_register_waiter(&waiters);
    assert(atomic_load(&waiters) == 1);
    int rc = rbipc_sync_wait_registered(&state, &futex_word, &waiters);
    while (rc == 0) {
        rbipc_sync_register_waiter(&waiters);
        rc = rbipc_sync_wait_registered(&state, &futex_word, &waiters);
    }
    assert(rc == RBIPC_ERR_TIMEOUT);
    /* Upon timeout return, waiter must be deregistered */
    assert(atomic_load(&waiters) == 0);
}

static void test_sync_backoff_and_timeout(void) {
    RBIPC_ATOMIC(uint32_t) futex_word;
    atomic_init(&futex_word, 0);
    RBIPC_ATOMIC(uint32_t) futex_waiters;
    atomic_init(&futex_waiters, 0);

    rbipc_sync_state_t state;
    /* Timeout of 1 nanosecond to trigger immediate expiration */
    rbipc_sync_state_init(&state, 1);

    int rc = rbipc_sync_backoff(&state, &futex_word, &futex_waiters);
    /* Should either wait or immediately timeout */
    while (rc == 0) {
        rc = rbipc_sync_backoff(&state, &futex_word, &futex_waiters);
    }
    assert(rc == RBIPC_ERR_TIMEOUT);

    /* NULL argument checks */
    assert(rbipc_sync_backoff(nullptr, &futex_word, &futex_waiters) ==
           RBIPC_ERR_INVAL);
    assert(rbipc_sync_backoff(&state, nullptr, &futex_waiters) ==
           RBIPC_ERR_INVAL);
    /* Backoff with NULL waiters should also work */
    rbipc_sync_state_init(&state, 1);
    rc = 0;
    while (rc == 0) {
        rc = rbipc_sync_backoff(&state, &futex_word, nullptr);
    }
    assert(rc == RBIPC_ERR_TIMEOUT);

    /* Saturating deadline addition must not wrap around to past */
    rbipc_sync_state_init(&state, UINT64_MAX - 1ULL);
    assert(state.has_deadline);
    assert(state.deadline_ns == UINT64_MAX);

    /* Zero-timeout adaptive backoff must expire immediately without spinning */
    rbipc_sync_state_init(&state, 0);
    assert(rbipc_sync_backoff_adaptive(&state, &futex_word, &futex_waiters,
                                       RBIPC_WAIT_ADAPTIVE, 32, nullptr,
                                       nullptr) == RBIPC_ERR_TIMEOUT);

    /* Waking without waiters (conditional bypass) */
    rbipc_sync_wake_one(&futex_word, &futex_waiters);
    assert(atomic_load(&futex_word) == 1);

    rbipc_sync_wake_all(&futex_word, &futex_waiters);
    assert(atomic_load(&futex_word) == 2);

    /* Waking with simulated waiters > 0 */
    atomic_store(&futex_waiters, 2);
    rbipc_sync_wake_one(&futex_word, &futex_waiters);
    assert(atomic_load(&futex_word) == 3);
    rbipc_sync_wake_all(&futex_word, &futex_waiters);
    assert(atomic_load(&futex_word) == 4);

    /* Proportional wake_n test */
    rbipc_sync_wake_n(&futex_word, &futex_waiters, 8);
    assert(atomic_load(&futex_word) == 5);

    /* Safe NULL wake */
    rbipc_sync_wake_one(nullptr, nullptr);
    rbipc_sync_wake_all(nullptr, nullptr);
    rbipc_sync_wake_n(nullptr, nullptr, 5);
}

static bool dummy_pred_true(RBIPC_UNUSED_PARAM(void *, arg)) {
    return true;
}

static bool dummy_pred_countdown(void *arg) {
    int *count = (int *)arg;
    if (*count > 0) {
        (*count)--;
        return false;
    }
    return true;
}

static void test_adaptive_spin_backoff(void) {
    RBIPC_ATOMIC(uint32_t) futex_word;
    atomic_init(&futex_word, 0);
    RBIPC_ATOMIC(uint32_t) futex_waiters;
    atomic_init(&futex_waiters, 0);

    rbipc_sync_state_t state;
    rbipc_sync_state_init(&state, 100000000ULL /* 100 ms */);

    /* Spin pause check */
    rbipc_sync_spin_pause(32);

    /* Adaptive backoff with predicate returning true immediately */
    int rc = rbipc_sync_backoff_adaptive(&state, &futex_word, &futex_waiters,
                                         RBIPC_WAIT_ADAPTIVE, 64,
                                         dummy_pred_true, nullptr);
    assert(rc == 0);
    /* No waiter registered or left behind */
    assert(atomic_load(&futex_waiters) == 0);

    /* Adaptive backoff with countdown predicate satisfying within spin budget
     */
    int countdown = 10;
    rc = rbipc_sync_backoff_adaptive(&state, &futex_word, &futex_waiters,
                                     RBIPC_WAIT_ADAPTIVE, 64,
                                     dummy_pred_countdown, &countdown);
    assert(rc == 0);
    assert(countdown == 0);
    assert(atomic_load(&futex_waiters) == 0);

    /* Adaptive backoff with NULL predicate falls back to standard backoff
     * (immediate timeout) */
    rbipc_sync_state_init(&state, 1);
    while (rc == 0) {
        rc = rbipc_sync_backoff_adaptive(&state, &futex_word, &futex_waiters,
                                         RBIPC_WAIT_ADAPTIVE, 64, nullptr,
                                         nullptr);
    }
    assert(rc == RBIPC_ERR_TIMEOUT);

    /* Zero-spin policy ignores predicate and falls back to futex wait */
    rbipc_sync_state_init(&state, 1);
    rc = 0;
    while (rc == 0) {
        rc = rbipc_sync_backoff_adaptive(&state, &futex_word, &futex_waiters,
                                         RBIPC_WAIT_ZERO_SPIN, 64,
                                         dummy_pred_true, nullptr);
    }
    assert(rc == RBIPC_ERR_TIMEOUT);

    /* NULL error checking */
    assert(rbipc_sync_backoff_adaptive(nullptr, &futex_word, &futex_waiters,
                                       RBIPC_WAIT_ADAPTIVE, 64, dummy_pred_true,
                                       nullptr) == RBIPC_ERR_INVAL);
    assert(rbipc_sync_backoff_adaptive(&state, nullptr, &futex_waiters,
                                       RBIPC_WAIT_ADAPTIVE, 64, dummy_pred_true,
                                       nullptr) == RBIPC_ERR_INVAL);
}

static void test_wait_policy_api(void) {
    rbipc_ring_t *ring = nullptr;
    int rc = rbipc_create_ex(nullptr, 1024, 64, RBIPC_CREATE_EXCL,
                             RBIPC_DEFAULT_SHM_MODE, &ring);
    assert(rc == RBIPC_OK);
    assert(ring != nullptr);

    /* Default must be ADAPTIVE */
    assert(rbipc_get_wait_policy(ring) == RBIPC_WAIT_ADAPTIVE);

    /* Change to ZERO_SPIN */
    assert(rbipc_set_wait_policy(ring, RBIPC_WAIT_ZERO_SPIN) == RBIPC_OK);
    assert(rbipc_get_wait_policy(ring) == RBIPC_WAIT_ZERO_SPIN);

    /* Change to HW_MONITOR */
    assert(rbipc_set_wait_policy(ring, RBIPC_WAIT_HW_MONITOR) == RBIPC_OK);
    assert(rbipc_get_wait_policy(ring) == RBIPC_WAIT_HW_MONITOR);

    /* Change to composite policy */
    assert(rbipc_set_wait_policy(
               ring, RBIPC_WAIT_ADAPTIVE | RBIPC_WAIT_HW_MONITOR) == RBIPC_OK);
    assert(rbipc_get_wait_policy(ring) ==
           (RBIPC_WAIT_ADAPTIVE | RBIPC_WAIT_HW_MONITOR));

    /* Invalid policy */
    assert(rbipc_set_wait_policy(ring, 0x00FFU) == RBIPC_ERR_INVAL);
    assert(rbipc_get_wait_policy(ring) ==
           (RBIPC_WAIT_ADAPTIVE | RBIPC_WAIT_HW_MONITOR));

    /* Change back to ZERO_SPIN */
    assert(rbipc_set_wait_policy(ring, RBIPC_WAIT_ZERO_SPIN) == RBIPC_OK);
    assert(rbipc_get_wait_policy(ring) == RBIPC_WAIT_ZERO_SPIN);

    /* NULL safety */
    assert(rbipc_set_wait_policy(nullptr, RBIPC_WAIT_ADAPTIVE) ==
           RBIPC_ERR_INVAL);
    assert(rbipc_get_wait_policy(nullptr) == RBIPC_WAIT_ADAPTIVE);

    /* Test write and read with HW_MONITOR policy */
    assert(rbipc_set_wait_policy(ring, RBIPC_WAIT_HW_MONITOR) == RBIPC_OK);
    void *wbuf = nullptr;
    uint64_t wt = 0;
    rc = rbipc_reserve_write(ring, 16, &wbuf, &wt);
    assert(rc == RBIPC_OK);
    assert(wbuf != nullptr);
    rc = rbipc_commit_write(ring, wt, 16);
    assert(rc == RBIPC_OK);

    const void *rbuf = nullptr;
    uint32_t rlen = 0;
    uint64_t rt = 0;
    rc = rbipc_read_acquire(ring, &rbuf, &rlen, &rt);
    assert(rc == RBIPC_OK);
    assert(rlen == 16);
    assert(rt == wt);
    rc = rbipc_read_release(ring, rt);
    assert(rc == RBIPC_OK);

    rbipc_detach(ring);
}

static void test_hardware_wait(void) {
    bool has_waitpkg = rbipc_cpu_has_waitpkg();
    bool has_wfxt = rbipc_cpu_has_wfxt();
    printf("  [test_hardware_wait] CPU features: waitpkg=%d, wfxt=%d\n",
           (int)has_waitpkg, (int)has_wfxt);

    RBIPC_ATOMIC(uint64_t) dummy_word;
    atomic_init(&dummy_word, 42);

    /* Invalid pointer check */
    assert(rbipc_sync_hardware_wait(nullptr, 1000, nullptr, nullptr) ==
           RBIPC_ERR_INVAL);

    /* Zero timeout with no satisfied predicate */
    assert(rbipc_sync_hardware_wait(&dummy_word, 0, nullptr, nullptr) ==
           RBIPC_ERR_TIMEOUT);

    /* Immediate predicate match */
    assert(rbipc_sync_hardware_wait(&dummy_word, 1000, dummy_pred_true,
                                    nullptr) == RBIPC_OK);

    /* Non-satisfied predicate returns OK if satisfied, or timeout/ENOSYS
     * depending on CPU support */
    int countdown = 3;
    int rc_pred = rbipc_sync_hardware_wait(&dummy_word, 1000,
                                           dummy_pred_countdown, &countdown);
    if (has_waitpkg || has_wfxt) {
        assert(rc_pred == RBIPC_OK || rc_pred == RBIPC_ERR_TIMEOUT);
    } else {
        assert(rc_pred == -ENOSYS);
    }

    /* Hardware wait execution edge cases */
    assert(rbipc_sync_hardware_wait(nullptr, 500, nullptr, nullptr) ==
           RBIPC_ERR_INVAL);
    assert(rbipc_sync_hardware_wait(&dummy_word, 500, dummy_pred_true,
                                    nullptr) == RBIPC_OK);
    assert(rbipc_sync_hardware_wait(&dummy_word, 0, nullptr, nullptr) ==
           RBIPC_ERR_TIMEOUT);

    /* Hardware wait execution or fallback behavior without predicate */
    int rc = rbipc_sync_hardware_wait(&dummy_word, 6000, nullptr, nullptr);
    if (has_waitpkg || has_wfxt) {
        assert(rc == RBIPC_ERR_TIMEOUT);
    } else {
        assert(rc == -ENOSYS);
    }

    /* Hardware wait substate validation (0 = C0.2, 1 = C0.1) */
    assert(rbipc_sync_hardware_wait_substate(nullptr, 500, nullptr, nullptr,
                                             0) == RBIPC_ERR_INVAL);
    assert(rbipc_sync_hardware_wait_substate(&dummy_word, 500, dummy_pred_true,
                                             nullptr, 0) == RBIPC_OK);
    assert(rbipc_sync_hardware_wait_substate(&dummy_word, 500, dummy_pred_true,
                                             nullptr, 1) == RBIPC_OK);
}

static void test_futex2_waitv(void) {
    bool has_waitv = rbipc_futex_has_waitv();
    printf("  [test_futex2_waitv] Kernel sys_futex_waitv support: %d\n",
           (int)has_waitv);
    bool has_u64 = rbipc_futex2_has_u64();
    printf("  [test_futex2_waitv] Kernel sys_futex_waitv 64-bit support: %d\n",
           (int)has_u64);
    /* Verify memoization returns consistent state in O(1) */
    assert(rbipc_futex2_has_u64() == has_u64);

    /* Parameter validation */
    assert(rbipc_futex_waitv(nullptr, 1, 1000) == -EINVAL);
    struct futex_waitv w_dummy = RBIPC_ZERO_INIT;
    assert(rbipc_futex_waitv(&w_dummy, 0, 1000) == -EINVAL);
    assert(rbipc_futex_waitv(&w_dummy, 129, 1000) == -EINVAL);

    /* Value mismatch immediate return */
    RBIPC_ATOMIC(uint32_t) fword = 100;
    struct futex_waitv w_test = {
        .val = 99, /* Mismatch with actual 100 */
        .uaddr = (uintptr_t)&fword,
        .flags = FUTEX2_SIZE_U32,
        .__reserved = 0,
    };
    int rc = rbipc_futex_waitv(&w_test, 1, 1000000);
    if (has_waitv) {
        assert(rc == -EAGAIN || rc == -EWOULDBLOCK);
    } else {
        assert(rc == -ENOSYS);
    }

    /* Timeout test */
    w_test.val = 100;                          /* Matching value */
    rc = rbipc_futex_waitv(&w_test, 1, 50000); /* 50 us */
    if (has_waitv) {
        assert(rc == -ETIMEDOUT);
    } else {
        assert(rc == -ENOSYS);
    }

    /* Test rbipc_futex_wait_or_shutdown */
    assert(rbipc_futex_wait_or_shutdown(nullptr, 100, nullptr, 1000) ==
           RBIPC_ERR_INVAL);
    RBIPC_ATOMIC(uint32_t) sflag = 0;
    /* Immediate return on mismatch */
    assert(rbipc_futex_wait_or_shutdown(&fword, 99, &sflag, 1000000) ==
           RBIPC_OK);
    /* Immediate return when shutdown flag is non-zero */
    atomic_store(&sflag, 1);
    assert(rbipc_futex_wait_or_shutdown(&fword, 100, &sflag, 1000000) ==
           RBIPC_OK);
    atomic_store(&sflag, 0);

    /* Timeout */
    assert(rbipc_futex_wait_or_shutdown(&fword, 100, &sflag, 50000) ==
           RBIPC_ERR_TIMEOUT);
    /* Test fallback when shutdown_flag is NULL */
    assert(rbipc_futex_wait_or_shutdown(&fword, 99, nullptr, 50000) ==
           RBIPC_OK);
    assert(rbipc_futex_wait_or_shutdown(&fword, 100, nullptr, 50000) ==
           RBIPC_ERR_TIMEOUT);

    /* Test rbipc_futex2_wait_slot_or_shutdown */
    RBIPC_ATOMIC(uint64_t) slot_seq = 200;
    assert(rbipc_futex2_wait_slot_or_shutdown(nullptr, 200, &sflag, 1000) ==
           RBIPC_ERR_INVAL);
    /* Immediate return on mismatch */
    assert(rbipc_futex2_wait_slot_or_shutdown(&slot_seq, 199, &sflag,
                                              1000000) == RBIPC_OK);
    /* Immediate return when shutdown flag is non-zero */
    atomic_store(&sflag, 1);
    assert(rbipc_futex2_wait_slot_or_shutdown(&slot_seq, 200, &sflag,
                                              1000000) == RBIPC_OK);
    atomic_store(&sflag, 0);

    /* Timeout */
    assert(rbipc_futex2_wait_slot_or_shutdown(&slot_seq, 200, &sflag, 50000) ==
           RBIPC_ERR_TIMEOUT);
    /* Test with NULL shutdown_flag */
    assert(rbipc_futex2_wait_slot_or_shutdown(&slot_seq, 199, nullptr, 50000) ==
           RBIPC_OK);
    assert(rbipc_futex2_wait_slot_or_shutdown(&slot_seq, 200, nullptr, 50000) ==
           RBIPC_ERR_TIMEOUT);

    /* Test rbipc_sync_wait_registered_or_shutdown */
    RBIPC_ATOMIC(uint32_t) sync_waiters = 0;
    rbipc_sync_state_t state;
    rbipc_sync_state_init(&state, 1); /* 1ns */
    rbipc_sync_register_waiter(&sync_waiters);
    assert(atomic_load(&sync_waiters) == 1);
    rc = rbipc_sync_wait_registered_or_shutdown(&state, &fword, &sync_waiters,
                                                &sflag);
    while (rc == 0) {
        rbipc_sync_register_waiter(&sync_waiters);
        rc = rbipc_sync_wait_registered_or_shutdown(&state, &fword,
                                                    &sync_waiters, &sflag);
    }
    assert(rc == RBIPC_ERR_TIMEOUT);
    assert(atomic_load(&sync_waiters) == 0);

    /* Pre-expired state */
    rbipc_sync_register_waiter(&sync_waiters);
    assert(rbipc_sync_wait_registered_or_shutdown(&state, &fword, &sync_waiters,
                                                  &sflag) == RBIPC_ERR_TIMEOUT);
    assert(atomic_load(&sync_waiters) == 0);

    /* Shutdown flag active returns immediately */
    atomic_store(&sflag, 1);
    rbipc_sync_state_init(&state, UINT64_MAX);
    rbipc_sync_register_waiter(&sync_waiters);
    assert(rbipc_sync_wait_registered_or_shutdown(&state, &fword, &sync_waiters,
                                                  &sflag) == RBIPC_OK);
    assert(atomic_load(&sync_waiters) == 0);
    atomic_store(&sflag, 0);

    /* NULL validation */
    assert(rbipc_sync_wait_registered_or_shutdown(
               nullptr, &fword, &sync_waiters, &sflag) == RBIPC_ERR_INVAL);
    assert(rbipc_sync_wait_registered_or_shutdown(
               &state, nullptr, &sync_waiters, &sflag) == RBIPC_ERR_INVAL);
    rbipc_sync_deregister_waiter(nullptr); /* NULL safety check */
}

static void test_futex2_slot_waiting(void) {
    RBIPC_ATOMIC(uint64_t) slot_seq = 500;
    RBIPC_ATOMIC(uint32_t) proxy_seq = 10;
    RBIPC_ATOMIC(uint32_t) shutdown_flag = 0;
    RBIPC_ATOMIC(uint32_t) waiters = 0;

    /* 1. Parameter validation for rbipc_sync_wait_slot_registered */
    rbipc_sync_state_t state;
    rbipc_sync_state_init(&state, 1000);
    rbipc_sync_register_waiter(&waiters);
    assert(rbipc_sync_wait_slot_registered(nullptr, &slot_seq, 500, &proxy_seq,
                                           &waiters,
                                           &shutdown_flag) == RBIPC_ERR_INVAL);
    assert(atomic_load(&waiters) == 0);

    rbipc_sync_register_waiter(&waiters);
    assert(rbipc_sync_wait_slot_registered(&state, nullptr, 500, &proxy_seq,
                                           &waiters,
                                           &shutdown_flag) == RBIPC_ERR_INVAL);
    assert(atomic_load(&waiters) == 0);

    /* 2. Parameter validation for rbipc_futex2_wait_slot_or_proxy_or_shutdown
     */
    assert(rbipc_futex2_wait_slot_or_proxy_or_shutdown(nullptr, 500, &proxy_seq,
                                                       &shutdown_flag, 1000) ==
           RBIPC_ERR_INVAL);

    /* 3. Immediate return on sequence mismatch (FUTEX_WAIT returns
     * -EAGAIN/EWOULDBLOCK) */
    int rc = rbipc_futex2_wait_slot_or_proxy_or_shutdown(
        &slot_seq, 499, &proxy_seq, &shutdown_flag, 1000000);
    assert(rc == RBIPC_OK);

    /* 4. Immediate return when shutdown flag is non-zero */
    atomic_store(&shutdown_flag, 1);
    rc = rbipc_futex2_wait_slot_or_proxy_or_shutdown(&slot_seq, 500, &proxy_seq,
                                                     &shutdown_flag, 1000000);
    assert(rc == RBIPC_OK);
    atomic_store(&shutdown_flag, 0);

    /* 5. Direct timeout in rbipc_futex2_wait_slot_or_proxy_or_shutdown */
    rc = rbipc_futex2_wait_slot_or_proxy_or_shutdown(&slot_seq, 500, &proxy_seq,
                                                     &shutdown_flag, 50000);
    assert(rc == RBIPC_ERR_TIMEOUT);

    /* Test fallback when proxy_seq is NULL */
    rc = rbipc_futex2_wait_slot_or_proxy_or_shutdown(&slot_seq, 499, nullptr,
                                                     &shutdown_flag, 50000);
    assert(rc == RBIPC_OK);
    rc = rbipc_futex2_wait_slot_or_proxy_or_shutdown(&slot_seq, 500, nullptr,
                                                     nullptr, 50000);
    assert(rc == RBIPC_ERR_TIMEOUT);

    /* 6. rbipc_sync_wait_slot_registered with pre-expired deadline */
    rbipc_sync_state_init(&state, 1); /* 1ns */
    rbipc_sync_register_waiter(&waiters);
    assert(atomic_load(&waiters) == 1);
    rc = rbipc_sync_wait_slot_registered(&state, &slot_seq, 500, &proxy_seq,
                                         &waiters, &shutdown_flag);
    while (rc == 0) {
        rbipc_sync_register_waiter(&waiters);
        rc = rbipc_sync_wait_slot_registered(&state, &slot_seq, 500, &proxy_seq,
                                             &waiters, &shutdown_flag);
    }
    assert(rc == RBIPC_ERR_TIMEOUT);
    assert(atomic_load(&waiters) == 0);

    /* Once expired, should return TIMEOUT immediately */
    rbipc_sync_register_waiter(&waiters);
    assert(rbipc_sync_wait_slot_registered(&state, &slot_seq, 500, &proxy_seq,
                                           &waiters, &shutdown_flag) ==
           RBIPC_ERR_TIMEOUT);
    assert(atomic_load(&waiters) == 0);

    /* 7. Shutdown flag active in rbipc_sync_wait_slot_registered */
    atomic_store(&shutdown_flag, 1);
    rbipc_sync_state_init(&state, UINT64_MAX);
    rbipc_sync_register_waiter(&waiters);
    assert(rbipc_sync_wait_slot_registered(&state, &slot_seq, 500, &proxy_seq,
                                           &waiters,
                                           &shutdown_flag) == RBIPC_OK);
    assert(atomic_load(&waiters) == 0);
    atomic_store(&shutdown_flag, 0);

    /* 8. Idempotency test of rbipc_sync_init_process */
    rbipc_sync_init_process();
    rbipc_sync_init_process();
}

typedef struct {
    RBIPC_ATOMIC(uint32_t) * futex_word;
    RBIPC_ATOMIC(uint32_t) * futex_waiters;
    RBIPC_ATOMIC(bool) started;
    RBIPC_ATOMIC(bool) woken;
    uint32_t expected_val;
} overflow_thread_arg_t;

static void *overflow_waiter_thread(void *arg) {
    overflow_thread_arg_t *targ = (overflow_thread_arg_t *)arg;
    rbipc_sync_register_waiter(targ->futex_waiters);
    atomic_store(&targ->started, true);
    RBIPC_ATOMIC(uint32_t) sflag = 0;
    int rc = rbipc_futex_wait_or_shutdown(targ->futex_word, targ->expected_val,
                                          &sflag, 2000000000ULL);
    rbipc_sync_deregister_waiter(targ->futex_waiters);
    if (rc == RBIPC_OK) {
        atomic_store(&targ->woken, true);
    }
    return nullptr;
}

static void test_monotonic_counter_overflow_wake(void) {
    RBIPC_ATOMIC(uint32_t) futex_word = 0x7fffffffU; /* 2^31 - 1 */
    RBIPC_ATOMIC(uint32_t) futex_waiters = 0;

    overflow_thread_arg_t arg = {.futex_word = &futex_word,
                                 .futex_waiters = &futex_waiters,
                                 .started = false,
                                 .woken = false,
                                 .expected_val = 0x7fffffffU};

    pthread_t th;
    pthread_create(&th, nullptr, overflow_waiter_thread, &arg);
    while (!atomic_load(&arg.started)) {
        rbipc_cpu_pause();
    }
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 5000000}; /* 5ms */
    nanosleep(&ts, nullptr);

    /* Wake across the signed boundary 0x7fffffff -> 0x80000000 */
    rbipc_sync_wake_one(&futex_word, &futex_waiters);
    pthread_join(th, nullptr);

    assert(atomic_load(&arg.woken) == true);
    assert(atomic_load(&futex_word) == 0x80000000U);

    /* Now test waking while already in the negative range: 0x80000000 ->
     * 0x80000001 */
    arg.started = false;
    arg.woken = false;
    arg.expected_val = 0x80000000U;

    pthread_create(&th, nullptr, overflow_waiter_thread, &arg);
    while (!atomic_load(&arg.started)) {
        rbipc_cpu_pause();
    }
    nanosleep(&ts, nullptr);

    rbipc_sync_wake_one(&futex_word, &futex_waiters);
    pthread_join(th, nullptr);

    assert(atomic_load(&arg.woken) == true);
    assert(atomic_load(&futex_word) == 0x80000001U);
}

int main(void) {
    printf("[test_unit_sync] Running tests...\n");
    test_sync_state();
    test_sync_backoff_and_timeout();
    test_asymmetric_waiter_registration();
    test_adaptive_spin_backoff();
    test_wait_policy_api();
    test_hardware_wait();
    test_futex2_waitv();
    test_futex2_slot_waiting();
    test_monotonic_counter_overflow_wake();
    printf("[test_unit_sync] All tests passed successfully.\n");
    return 0;
}
