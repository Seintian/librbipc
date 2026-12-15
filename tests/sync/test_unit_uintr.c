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
#include <stdatomic.h>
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
    /* Vector 0 and out-of-range vectors must always be rejected defensively */
    assert(rbipc_uintr_signal_peer(0) == false);
    assert(rbipc_uintr_signal_peer(RBIPC_UINTR_MAX_PEERS) == false);

    if (!rbipc_uintr_available()) {
        assert(rbipc_uintr_signal_peer(1) == false);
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
}

int main(void) {
    printf("[test_unit_uintr] Running user-space hardware interrupt (UINTR) "
           "tests...\n");

    test_uintr_probes();
    test_uintr_signaling_and_lifecycle();
    test_uintr_waiter_mask_coordination();

    printf("[test_unit_uintr] All user interrupt tests passed successfully.\n");
    return 0;
}
