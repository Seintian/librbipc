/**
 * @file test_unit_uintr.c
 * @brief Unit tests for user-space hardware interrupts (Intel UINTR /
 * SENDUIPI) probing, lifecycle wrappers, and ABI v3 SHM waiter-mask
 * coordination.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc.h"
#include "rbipc_cstd.h"
#include "rbipc_uintr.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

static void dummy_uintr_handler(void *frame, uint64_t vector) {
    (void)frame;
    (void)vector;
}

static void test_uintr_probes(void) {
    bool uintr_supported = rbipc_uintr_available();
    /* Cached second call must agree identically */
    assert(rbipc_uintr_available() == uintr_supported);
    printf(
        "  [probe] Intel User Interrupts (UINTR / SENDUIPI) supported: %s\n",
        uintr_supported ? "YES" : "NO (CPU lacking UINTR or kernel support)");
}

static void test_uintr_signaling_and_lifecycle(void) {
    /* Out-of-range vectors must always be rejected defensively */
    assert(rbipc_uintr_signal_peer(RBIPC_UINTR_MAX_PEERS) == false);

    if (!rbipc_uintr_available()) {
        /* 0-based uipi_index 0 and 1 cleanly return false when UINTR is
         * unsupported */
        assert(rbipc_uintr_signal_peer(0) == false);
        assert(rbipc_uintr_signal_peer(1) == false);
        assert(rbipc_uintr_stui() == false);
        assert(rbipc_uintr_clui() == false);
        assert(rbipc_uintr_testui() == false);
        assert(rbipc_uintr_wait(0) == RBIPC_ERR_NOTSUP);
        assert(rbipc_uintr_register_receiver(0, dummy_uintr_handler) ==
               RBIPC_ERR_NOTSUP);
        assert(rbipc_uintr_unregister_receiver(-1) == RBIPC_ERR_NOTSUP);
        assert(rbipc_uintr_register_sender(0) == RBIPC_ERR_NOTSUP);
        assert(rbipc_uintr_unregister_sender(0) == RBIPC_ERR_NOTSUP);
    }
}

static void test_uintr_waiter_mask_coordination(void) {
    /* Defensive NULL and out-of-range checks */
    assert(rbipc_uintr_set_waiter_bit(nullptr, 0) == false);
    assert(rbipc_uintr_clear_waiter_bit(nullptr, 0) == false);
    assert(rbipc_uintr_get_waiter_mask(nullptr) == 0ULL);

    rbipc_shm_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    atomic_init(&hdr.uintr_waiter_mask, 0ULL);
    atomic_init(&hdr.uintr_peer_count, 0U);

    assert(rbipc_uintr_set_waiter_bit(&hdr, RBIPC_UINTR_MAX_PEERS) == false);
    assert(rbipc_uintr_clear_waiter_bit(&hdr, RBIPC_UINTR_MAX_PEERS) == false);

    /* Arm peer 3 and peer 63 */
    assert(rbipc_uintr_set_waiter_bit(&hdr, 3) == true);
    /* Duplicate arming is idempotent and does not double-count */
    assert(rbipc_uintr_set_waiter_bit(&hdr, 3) == false);
    assert(rbipc_uintr_set_waiter_bit(&hdr, 63) == true);

    assert(rbipc_uintr_get_waiter_mask(&hdr) == ((1ULL << 3) | (1ULL << 63)));
    assert(atomic_load_explicit(&hdr.uintr_peer_count, memory_order_relaxed) ==
           2U);

    /* Clear peer 3; duplicate clear is idempotent */
    assert(rbipc_uintr_clear_waiter_bit(&hdr, 3) == true);
    assert(rbipc_uintr_clear_waiter_bit(&hdr, 3) == false);
    assert(rbipc_uintr_get_waiter_mask(&hdr) == (1ULL << 63));
    assert(atomic_load_explicit(&hdr.uintr_peer_count, memory_order_relaxed) ==
           1U);

    /* Clear peer 63 */
    assert(rbipc_uintr_clear_waiter_bit(&hdr, 63) == true);
    assert(rbipc_uintr_get_waiter_mask(&hdr) == 0ULL);
    assert(atomic_load_explicit(&hdr.uintr_peer_count, memory_order_relaxed) ==
           0U);

    /* Underflow / SHM corruption immunity: even if uintr_peer_count is
     * corrupted to 0 while a bit is armed, clearing must NOT wrap to
     * UINT32_MAX; popcount keeps it exact. */
    atomic_store_explicit(&hdr.uintr_waiter_mask, (1ULL << 5),
                          memory_order_relaxed);
    atomic_store_explicit(&hdr.uintr_peer_count, 0U, memory_order_relaxed);
    assert(rbipc_uintr_clear_waiter_bit(&hdr, 5) == true);
    assert(atomic_load_explicit(&hdr.uintr_peer_count, memory_order_relaxed) ==
           0U);
}

#define UINTR_STRESS_THREADS 8U
#define UINTR_STRESS_OPS 20000U

typedef struct {
    rbipc_shm_header_t *hdr;
    uint32_t seed;
} uintr_stress_arg_t;

/**
 * @brief Deterministic per-thread xorshift32 PRNG (rand() is not
 *        thread-safe); a zero state is a fixed point, so seeds must be
 *        non-zero.
 */
static uint32_t uintr_stress_next(uint32_t *state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static void *uintr_stress_thread(void *arg) {
    uintr_stress_arg_t *a = (uintr_stress_arg_t *)arg;
    uint32_t state = a->seed;
    for (uint32_t i = 0; i < UINTR_STRESS_OPS; ++i) {
        uint32_t peer =
            uintr_stress_next(&state) % (uint32_t)RBIPC_UINTR_MAX_PEERS;
        if (uintr_stress_next(&state) & 1U) {
            (void)rbipc_uintr_set_waiter_bit(a->hdr, peer);
        } else {
            (void)rbipc_uintr_clear_waiter_bit(a->hdr, peer);
        }
    }
    return nullptr;
}

/**
 * @brief Concurrent set/clear of overlapping peer bits must keep
 *        uintr_peer_count exactly equal to popcount(uintr_waiter_mask).
 *
 * @details Regression test for the torn popcount-store RMW: with the former
 *          `atomic_store(popcount(next))` implementation, two concurrent
 *          peers could publish stale counts derived from lost mask updates.
 *          The delta-atomic mutators (fetch_add on every 0->1 transition,
 *          fetch_sub on every 1->0 transition, both fields zero-initialized
 *          at ring creation) make the invariant hold for any interleaving.
 *
 *          Pure SHM atomic coordination: no UINTR hardware is touched, so —
 *          like test_uintr_waiter_mask_coordination() — this runs
 *          unconditionally on every host (no rbipc_uintr_available() gate).
 */
static void test_uintr_waiter_count_concurrent_delta(void) {
    rbipc_shm_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    atomic_init(&hdr.uintr_waiter_mask, 0ULL);
    atomic_init(&hdr.uintr_peer_count, 0U);

    pthread_t threads[UINTR_STRESS_THREADS];
    uintr_stress_arg_t args[UINTR_STRESS_THREADS];
    for (uint32_t i = 0; i < UINTR_STRESS_THREADS; ++i) {
        args[i].hdr = &hdr;
        args[i].seed = 0x9E3779B9U ^ (i * 2654435761U + 1U);
        assert(pthread_create(&threads[i], nullptr, uintr_stress_thread,
                              &args[i]) == 0);
    }
    for (uint32_t i = 0; i < UINTR_STRESS_THREADS; ++i) {
        assert(pthread_join(threads[i], nullptr) == 0);
    }

    uint64_t mask = rbipc_uintr_get_waiter_mask(&hdr);
    uint32_t count =
        atomic_load_explicit(&hdr.uintr_peer_count, memory_order_relaxed);
    uint32_t expected = 0;
    for (uint32_t b = 0; b < 64U; ++b) {
        expected += (uint32_t)((mask >> b) & 1ULL);
    }
    assert(count == expected);
}

int main(void) {
    printf("[test_unit_uintr] Running user-space hardware interrupt (UINTR) "
           "tests...\n");

    test_uintr_probes();
    test_uintr_signaling_and_lifecycle();
    test_uintr_waiter_mask_coordination();
    test_uintr_waiter_count_concurrent_delta();

    printf("[test_unit_uintr] All user interrupt tests passed successfully.\n");
    return 0;
}
