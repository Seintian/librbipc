/**
 * @file test_unit_slot.c
 * @brief Unit tests for slot state machine and peer crash detection
 */

#include "rbipc.h"
#include "rbipc_slot.h"
#include <stdio.h>
#include <assert.h>
#include <unistd.h>
#include <sys/wait.h>

static void test_slot_state_lifecycle(void) {
    rbipc_slot_t slots[4];
    rbipc_slot_init_table(slots, 4);

    for (uint32_t i = 0; i < 4; ++i) {
        assert(atomic_load(&slots[i].sequence) == i);
        assert(atomic_load(&slots[i].state) == RBIPC_SLOT_EMPTY);
        assert(atomic_load(&slots[i].producer_pid) == 0);
        assert(atomic_load(&slots[i].len) == 0);
        assert(atomic_load(&slots[i].consumer_pid) == 0);
        assert(atomic_load(&slots[i].acquire_timestamp_ns) == 0);
    }

    /* Reserve slot 0 */
    rbipc_slot_mark_reserved(&slots[0], getpid());
    assert(atomic_load(&slots[0].state) == RBIPC_SLOT_RESERVED);
    assert(atomic_load(&slots[0].producer_pid) == (uint32_t)getpid());

    /* Commit slot 0 */
    rbipc_slot_commit(&slots[0], 0, 128);
    assert(atomic_load(&slots[0].state) == RBIPC_SLOT_COMMITTED);
    assert(atomic_load(&slots[0].sequence) == 1);
    assert(atomic_load(&slots[0].len) == 128);

    /* Release slot 0 */
    rbipc_slot_release(&slots[0], 0, 4);
    assert(atomic_load(&slots[0].state) == RBIPC_SLOT_EMPTY);
    assert(atomic_load(&slots[0].sequence) == 4);

    /* Test mark acquired and consumer crash recovery */
    rbipc_slot_mark_acquired(&slots[0], getpid(), 123456);
    assert(atomic_load(&slots[0].consumer_pid) == (uint32_t)getpid());
    assert(atomic_load(&slots[0].acquire_timestamp_ns) == 123456);

    /* Release should clear consumer_pid and timestamp */
    rbipc_slot_release(&slots[0], 0, 4);
    assert(atomic_load(&slots[0].consumer_pid) == 0);
    assert(atomic_load(&slots[0].acquire_timestamp_ns) == 0);

    /* Test Poison transition */
    rbipc_slot_mark_reserved(&slots[1], getpid());
    assert(rbipc_slot_poison(&slots[1], 1) == true);
    assert(atomic_load(&slots[1].state) == RBIPC_SLOT_POISONED);
    assert(atomic_load(&slots[1].sequence) == 2);

    /* Poisoning already poisoned slot should return false */
    assert(rbipc_slot_poison(&slots[1], 1) == false);

    /* NULL safety */
    rbipc_slot_init_table(nullptr, 0);
    rbipc_slot_mark_reserved(nullptr, 0);
    rbipc_slot_commit(nullptr, 0, 0);
    assert(rbipc_slot_poison(nullptr, 0) == false);
    rbipc_slot_release(nullptr, 0, 0);
}

static void test_peer_liveness(void) {
    /* Invalid PID */
    assert(rbipc_slot_is_peer_alive(0) == false);
    assert(rbipc_slot_is_peer_alive(-1) == false);

    /* Current process is definitely alive */
    assert(rbipc_slot_is_peer_alive(getpid()) == true);

    /* Dead process test */
    pid_t pid = fork();
    if (pid == 0) {
        _exit(0);
    }
    waitpid(pid, nullptr, 0);
    /* Now pid is dead */
    assert(rbipc_slot_is_peer_alive(pid) == false);

    /* Non-existent large PID test */
    assert(rbipc_slot_is_peer_alive(9999999) == false);
}

static void test_slot_release_ownership_hygiene(void) {
    /* Regression (BUG-5): packed release must clear ALL Tier-1 ownership
     * fields. Stale state=RESERVED plus a stale dead producer_pid made the
     * audit's dead-producer recovery falsely poison the next turn of the
     * slot (that path has no grace period), and stale consumer fields
     * exposed mid-write slots to lease revocation. */
    rbipc_slot_t slots[2];
    rbipc_slot_init_table(slots, 2);

    /* Packed release: mark reserved, then release_packed must reset every
     * ownership field to its vacant value. */
    rbipc_slot_mark_reserved(&slots[0], getpid());
    rbipc_slot_mark_acquired(&slots[0], getpid(), 123456U);
    assert(atomic_load(&slots[0].state) == RBIPC_SLOT_RESERVED);
    assert(atomic_load(&slots[0].producer_pid) == (uint32_t)getpid());
    assert(atomic_load(&slots[0].consumer_pid) == (uint32_t)getpid());
    assert(atomic_load(&slots[0].acquire_timestamp_ns) == 123456U);

    assert(rbipc_slot_release_packed(&slots[0], 0, 2) == true);
    assert(atomic_load(&slots[0].state) == RBIPC_SLOT_EMPTY);
    assert(atomic_load(&slots[0].producer_pid) == 0);
    assert(atomic_load(&slots[0].consumer_pid) == 0);
    assert(atomic_load(&slots[0].acquire_timestamp_ns) == 0);
    /* Packed release publishes the vacancy as a packed descriptor word
     * (sequence in the high bits, len 0, state EMPTY). */
    assert(atomic_load(&slots[0].sequence) ==
           rbipc_slot_pack(2, 0, RBIPC_SLOT_EMPTY));

    /* Non-packed release: producer ownership must be cleared too. */
    rbipc_slot_mark_reserved(&slots[1], getpid());
    rbipc_slot_mark_acquired(&slots[1], getpid(), 999U);
    assert(rbipc_slot_release_ex(&slots[1], 1, 2, getpid()) == true);
    assert(atomic_load(&slots[1].state) == RBIPC_SLOT_EMPTY);
    assert(atomic_load(&slots[1].producer_pid) == 0);
    assert(atomic_load(&slots[1].consumer_pid) == 0);
    assert(atomic_load(&slots[1].acquire_timestamp_ns) == 0);
    assert(atomic_load(&slots[1].sequence) == 3);
}

int main(void) {
    printf("[test_unit_slot] Running tests...\n");
    test_slot_state_lifecycle();
    test_peer_liveness();
    test_slot_release_ownership_hygiene();
    printf("[test_unit_slot] All tests passed successfully.\n");
    return 0;
}
